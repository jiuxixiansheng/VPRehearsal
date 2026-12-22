using UnrealBuildTool;

public class VPForegroundEditor : ModuleRules
{
    public VPForegroundEditor(ReadOnlyTargetRules Target) : base(Target)
    {
        PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
        PrivateDependencyModuleNames.AddRange(new[]
        {
            "Core", "CoreUObject", "Engine", "Slate", "SlateCore", "UnrealEd",
            "ToolMenus", "DisplayCluster", "DisplayClusterConfiguration", "NavigationSystem",
            "ContentBrowser", "ContentBrowserData", "AssetRegistry", "EditorWidgets",
            "LevelSequence", "MovieScene", "MovieSceneTracks"
        });
    }
}
