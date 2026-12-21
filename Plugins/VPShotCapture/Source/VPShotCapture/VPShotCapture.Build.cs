using UnrealBuildTool;

public class VPShotCapture : ModuleRules
{
    public VPShotCapture(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        PrivateDependencyModuleNames.AddRange(new[]
        {
            "Core", "CoreUObject", "Engine", "CinematicCamera", "EnhancedInput",
            "InputCore", "ImageCore", "ImageWrapper", "RenderCore", "RHI"
        });
    }
}
