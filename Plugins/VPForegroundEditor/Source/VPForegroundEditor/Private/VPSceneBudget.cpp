#include "VPSceneBudget.h"

#include "VPSceneCatalog.h"
#include "Engine/Level.h"
#include "Engine/LevelStreaming.h"
#include "Engine/Scene.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "LevelUtils.h"
#include "SceneView.h"
#include "SceneViewExtension.h"
#include "Misc/AutomationTest.h"

namespace VPForeground
{
namespace
{
// In UE 5.8, an explicitly ray-traced skylight can force a ray tracing pass
// even for a view with bAllowRayTracing=false. Use a tagged, reversible CVar
// override for that one pass while the editor hosts a visible set.
const FName SkyBudgetTag(TEXT("VPForegroundEditor.Preview"));
IConsoleVariable* SkySamples()
{
    return IConsoleManager::Get().FindConsoleVariable(TEXT("r.RayTracing.SkyLight.SamplesPerPixel"));
}

// Check the editor catalog, without modifying any actor or map package.
bool HasVisibleSet(UWorld* Host)
{
    if (!IsValid(Host) || !Host->PersistentLevel || Host->GetStreamingLevels().IsEmpty()) return false;
    for (int32 Slot : SceneSlots(Host))
    {
        const FName Package = BoundPackage(Host, Slot);
        if (Package.IsNone()) continue;
        const ULevelStreaming* Stream = FLevelUtils::FindStreamingLevel(Host, Package);
        if (Stream && Stream->GetLoadedLevel() && Stream->GetLoadedLevel()->bIsVisible) return true;
    }
    return false;
}

// UE 5.8 project settings already select software Lumen (GI 1 / reflections 2).
// Limit overrides after all camera/volume blends, including unbounded art PPVs.
// Never upgrade a cheaper view (e.g. monitor captures with GI disabled) to Lumen.
void ApplyPreviewBudget(FPostProcessSettings& PP, FEngineShowFlags& Flags)
{
    PP.LumenRayLightingMode = ELumenRayLightingModeOverride::SurfaceCache;
    PP.LumenSceneLightingQuality = FMath::Min(PP.LumenSceneLightingQuality, 0.5f);
    PP.LumenSceneDetail = FMath::Min(PP.LumenSceneDetail, 0.5f);
    PP.LumenFinalGatherQuality = FMath::Min(PP.LumenFinalGatherQuality, 0.5f);
    PP.LumenSceneLightingUpdateSpeed = FMath::Min(PP.LumenSceneLightingUpdateSpeed, 1.0f);
    PP.LumenFinalGatherLightingUpdateSpeed = FMath::Min(PP.LumenFinalGatherLightingUpdateSpeed, 1.0f);
    PP.LumenSceneViewDistance = FMath::Min(PP.LumenSceneViewDistance, 10000.0f);
    PP.LumenMaxTraceDistance = FMath::Min(PP.LumenMaxTraceDistance, 10000.0f);
    PP.LumenSurfaceCacheResolution = FMath::Min(PP.LumenSurfaceCacheResolution, 0.5f);
    PP.LumenReflectionQuality = FMath::Min(PP.LumenReflectionQuality, 0.5f);
    PP.LumenMaxRoughnessToTraceReflections = FMath::Min(PP.LumenMaxRoughnessToTraceReflections, 0.3f);
    PP.LumenMaxReflectionBounces = 1;
    PP.LumenMaxRefractionBounces = 0;
    PP.LumenFrontLayerTranslucencyReflections = false;
    PP.ScreenSpaceReflectionQuality = FMath::Min(PP.ScreenSpaceReflectionQuality, 25.0f);
    PP.AmbientOcclusionQuality = FMath::Min(PP.AmbientOcclusionQuality, 25.0f);
    PP.RayTracingAO = false;
    PP.TranslucencyType = ETranslucencyType::Raster;
    PP.bMegaLights = false;
    PP.MegaLightsFrontLayerTranslucency = false;
    PP.BloomMethod = BM_SOG;
    PP.MotionBlurAmount = 0.0f;
    PP.DepthOfFieldFocalDistance = 0.0f;
    PP.DepthOfFieldScale = 0.0f;

    // Keep ordinary dynamic shadows, atmosphere, clouds, height fog, exposure,
    // color grading and pixel density. Skip the more costly secondary passes.
    Flags.SetContactShadows(false);
    Flags.SetCapsuleShadows(false);
    Flags.SetVolumetricFog(false);
    Flags.SetLightShafts(false);
    Flags.SetDepthOfField(false);
    Flags.SetMotionBlur(false);
    Flags.SetLensFlares(false);
}

class FSetPreviewExtension final : public FWorldSceneViewExtension
{
public:
    using FWorldSceneViewExtension::FWorldSceneViewExtension;

    int32 GetPriority() const override { return -100; }

    void SetupView(FSceneViewFamily& Family, FSceneView& View) override
    {
        if (Family.EngineShowFlags.PathTracing || Family.EngineShowFlags.RayTracingDebug) return;
        View.bAllowRayTracing = false;
        ApplyPreviewBudget(View.FinalPostProcessSettings, Family.EngineShowFlags);
    }
};
}

void FSceneBudget::Update(UWorld* Host, UWorld* ViewWorld)
{
    if (!IsValid(ViewWorld) || !HasVisibleSet(Host))
    {
        Reset();
    }
    else if (ActiveWorld.Get() != ViewWorld)
    {
        Reset();
        ActiveWorld = ViewWorld;
        // PIE shares the editor's renderer and must not remove its override.
        if (Host == ViewWorld)
        {
            if (IConsoleVariable* Samples = SkySamples())
            {
                Samples->Set(0, ECVF_SetByPluginHighPriority, SkyBudgetTag);
                bOwnsSkyOverride = true;
            }
        }
        Extension = FSceneViewExtensions::NewExtension<FSetPreviewExtension>(ViewWorld);
        UE_LOG(LogTemp, Display, TEXT("VPScene low software Lumen preview active: %s"), *ViewWorld->GetPathName());
    }
}

void FSceneBudget::Reset()
{
    Extension.Reset();
    ActiveWorld.Reset();
    if (bOwnsSkyOverride)
    {
        if (IConsoleVariable* Samples = SkySamples())
            Samples->Unset(ECVF_SetByPluginHighPriority, SkyBudgetTag);
        bOwnsSkyOverride = false;
    }
}

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVPPreviewBudgetTest, "VP.ForegroundEditor.PreviewBudget",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FVPPreviewBudgetTest::RunTest(const FString& Parameters)
{
    FPostProcessSettings PP;
    FEngineShowFlags Flags(ESFIM_Game);
    Flags.SetDynamicShadows(true);
    Flags.SetVolumetricFog(true);
    PP.DynamicGlobalIlluminationMethod = EDynamicGlobalIlluminationMethod::None;
    PP.LumenSceneLightingQuality = 4.0f;
    PP.LumenFinalGatherQuality = 2.0f;
    PP.LumenReflectionQuality = 0.25f;
    PP.LumenFrontLayerTranslucencyReflections = true;
    PP.LumenMaxReflectionBounces = 8;
    PP.RayTracingAO = true;
    PP.bMegaLights = true;
    PP.AutoExposureBias = 1.25f;
    ApplyPreviewBudget(PP, Flags);
    TestTrue(TEXT("Lumen budget"), PP.LumenSceneLightingQuality == 0.5f && PP.LumenFinalGatherQuality == 0.5f);
    TestTrue(TEXT("Preserve cheaper capture"), PP.DynamicGlobalIlluminationMethod == EDynamicGlobalIlluminationMethod::None
        && PP.LumenReflectionQuality == 0.25f);
    TestTrue(TEXT("No extra ray passes"), !PP.RayTracingAO && !PP.bMegaLights
        && !PP.LumenFrontLayerTranslucencyReflections && PP.LumenMaxReflectionBounces == 1);
    TestTrue(TEXT("Keep shadows and exposure"), Flags.DynamicShadows && !Flags.VolumetricFog && PP.AutoExposureBias == 1.25f);
    return true;
}
#endif
}
