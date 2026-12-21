#pragma once

#include "Editor.h"
#include "EditorLevelUtils.h"
#include "Engine/Level.h"
#include "Engine/LevelStreamingAlwaysLoaded.h"
#include "Engine/MapBuildDataRegistry.h"
#include "GameFramework/WorldSettings.h"
#include "HAL/FileManager.h"
#include "LevelUtils.h"
#include "Misc/PackageName.h"
#include "UObject/ObjectVersion.h"
#include "UObject/Package.h"

namespace VPForeground
{
// A Git LFS pointer is a file, but it cannot be opened as a map. Check both the
// incoming file and a possible rollback before detaching anything from the world.
inline bool IsMapAvailable(FName Package)
{
    FString Filename;
    if (!FPackageName::DoesPackageExist(Package.ToString(), &Filename)
        || !Filename.EndsWith(FPackageName::GetMapPackageExtension()))
    {
        return false;
    }
    TUniquePtr<FArchive> File(IFileManager::Get().CreateFileReader(*Filename));
    uint32 Magic = 0;
    if (File && File->TotalSize() >= sizeof(Magic))
    {
        *File << Magic;
    }
    return Magic == PACKAGE_FILE_TAG;
}

// Only streams created for a visible descendant carry an owner. The editor-only
// keyword lives on the host's streaming entry and disappears with that entry.
inline FString NestedKeyword(int32 Slot)
{
    return FString::Printf(TEXT("VPForeground.Nested.%d"), Slot);
}

int32 NestedOwner(const ULevelStreaming* Stream);
TArray<ULevelStreaming*> NestedStreams(UWorld* World, int32 Slot);

// Keep the editor's placement with the binding on the persistent map, never in an
// art package. An unloaded slot has no ULevelStreaming object and no hard references.
struct FScenePlacement
{
    FName Package;
    FTransform Transform = FTransform::Identity;
    FLinearColor Color = FLinearColor::White;
    FName Folder;
    int32 Slot = 0;
    bool bWasVisible = false;
    bool bNested = false;

    FString Prefix() const
    {
        return FString::Printf(TEXT("VPForeground.Placement.%d:"), Slot);
    }

    FString Encode() const
    {
        return Prefix() + Package.ToString() + TEXT(";") + Transform.ToString()
            + TEXT(";") + Color.ToString() + TEXT(";") + Folder.ToString();
    }

    bool Read(const AWorldSettings& Settings)
    {
        const FString Start = Prefix() + Package.ToString() + TEXT(";");
        for (FName Tag : Settings.Tags)
        {
            FString Value = Tag.ToString();
            if (Value.RemoveFromStart(Start))
            {
                FString Pose, Tail, Tint, Path;
                if (Value.Split(TEXT(";"), &Pose, &Tail) && Tail.Split(TEXT(";"), &Tint, &Path)
                    && Transform.InitFromString(Pose) && Transform.IsValid() && Color.InitFromString(Tint))
                {
                    Folder = FName(*Path);
                    return true;
                }
                return false;
            }
        }
        return false;
    }

    void Write(AWorldSettings& Settings) const
    {
        const FName Value(*Encode());
        if (Settings.ActorHasTag(Value))
        {
            return;
        }
        const FString Start = Prefix();
        Settings.Tags.RemoveAll([&](FName Tag) { return Tag.ToString().StartsWith(Start); });
        Settings.Tags.Add(Value);
        Settings.MarkPackageDirty();
    }

    ULevelStreaming* Load(UWorld* World) const
    {
        UEditorLevelUtils::FAddLevelToWorldParams Params(ULevelStreamingAlwaysLoaded::StaticClass(), Package);
        Params.Transform = Transform;
        Params.LevelStreamingCreatedCallback = [this](ULevelStreaming* Stream)
        {
            Stream->LevelColor = Color;
            if (bNested) Stream->Keywords.Add(NestedKeyword(Slot));
            if (!Folder.IsNone())
            {
                Stream->SetFolderPath(Folder);
            }
        };
        ULevelStreaming* Result = UEditorLevelUtils::AddLevelToWorld(World, Params);
        if (Result && !Result->GetLoadedLevel())
        {
            UEditorLevelUtils::RemoveInvalidLevelFromWorld(Result);
            return nullptr;
        }
        return Result;
    }
};

inline bool HasUnsavedSceneWork(ULevel* Level)
{
    if (Level->GetOutermost()->IsDirty()
        || (Level->MapBuildData && Level->MapBuildData->GetOutermost()->IsDirty()))
    {
        return true;
    }
    for (const UPackage* Package : Level->GetLoadedExternalObjectPackages())
    {
        if (Package && Package->IsDirty())
        {
            return true;
        }
    }
    return false;
}

inline FString SlotLabel(int32 Slot, FName Package)
{
    const FString Name = FPackageName::GetShortName(Package);
    if (Name == TEXT("L_MansLab_5G_RedEye")) return TEXT("红眼实验室");
    if (Name == TEXT("SceneB2_LivingRoom")) return TEXT("林亘家客厅");
    if (Name == TEXT("L_Subway_Nanxing_Film")) return TEXT("南星地铁");
    if (Name == TEXT("Example")) return TEXT("实验室");
    return Package.IsNone() ? FString::Printf(TEXT("场景 %d"), Slot) : Name;
}

// Plans hold value copies only. RemoveLevelsFromWorld may collect the previous world assets.
struct FSceneSwitch
{
    TArray<FScenePlacement> Outgoing;
    TOptional<FScenePlacement> Incoming;
    TSet<FName> Seen;
    bool bKeepRoot = false;
    int32 NestedCount = 0;

    FString Prepare(UWorld* World, int32 Slot, FName Package, ULevelStreaming* Host, bool bTarget);
    FString Execute(UWorld* World);
};
}
