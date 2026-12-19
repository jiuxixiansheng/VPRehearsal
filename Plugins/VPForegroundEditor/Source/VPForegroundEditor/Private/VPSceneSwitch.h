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

// A plan is fully validated before changing any selection, tags or streaming entries.
// Only keep value copies across the editor's GC boundary.
struct FSceneSwitch
{
    TArray<FScenePlacement> Outgoing;
    TOptional<FScenePlacement> Incoming;
    TSet<FName> Seen;

    FString Prepare(UWorld* World, int32 Slot, FName Package, ULevelStreaming* Host, bool bTarget)
    {
        FScenePlacement Item;
        Item.Slot = Slot;
        Item.Package = Package;
        const FString ShortName = FPackageName::GetShortName(Package);
        if (Seen.Contains(Package) || Package == World->GetOutermost()->GetFName()
            || ShortName == TEXT("YY_LED_Rig") || ShortName == TEXT("YY_LED_Content"))
        {
            return FString::Printf(TEXT("场景绑定重复或指向常驻层，已取消切换。%s"), *ShortName);
        }
        Seen.Add(Package);
        if (Host)
        {
            ULevel* Level = Host->GetLoadedLevel();
            if (!Level || Host->GetClass() != ULevelStreamingAlwaysLoaded::StaticClass()
                || Level->IsPersistentLevel() || Level->GetOutermost()->GetFName() != Package
                || Level->GetWorld() != World || Host->HasAnyFlags(RF_Transient))
            {
                return FString::Printf(TEXT("请检查 %s 是否是已就绪的常驻美术子关卡。"), *ShortName);
            }
            if (bTarget)
            {
                return {};
            }
            if (FLevelUtils::IsLevelLocked(Level) || HasUnsavedSceneWork(Level))
            {
                return FString::Printf(TEXT("%s 已锁定或有未保存修改。请先解锁或保存，再切换。"), *ShortName);
            }
            if (!Host->EditorStreamingVolumes.IsEmpty() || !Host->Keywords.IsEmpty()
                || Host->GetPriority() != 0 || !Host->LODPackageNames.IsEmpty()
                || Host->bIsStatic || Host->bClientOnlyVisible || Host->bShouldBlockOnLoad
                || Host->bShouldBlockOnUnload || !IsMapAvailable(Package))
            {
                return FString::Printf(TEXT("%s 有额外流送设置或缺少磁盘文件，已保留当前场景。"), *ShortName);
            }
            Item.Transform = Host->LevelTransform;
            Item.Color = Host->LevelColor;
            Item.Folder = Host->GetFolderPath();
            Item.bWasVisible = Level->bIsVisible;
            if (!Item.Transform.IsValid() || Item.Encode().Len() >= NAME_SIZE)
            {
                return FString::Printf(TEXT("无法保存 %s 的位置，已取消切换。"), *ShortName);
            }
            Outgoing.Add(Item);
        }
        else if (bTarget)
        {
            if (!IsMapAvailable(Package))
            {
                return FString::Printf(TEXT("无法读取场景 %s，请先检查地图路径和 Git LFS 下载。"), *Package.ToString());
            }
            if (!Item.Read(*World->GetWorldSettings()))
            {
                return FString::Printf(TEXT("缺少 %s 的位置记录。请在 Levels 中添加并确认位置后再切换。"), *ShortName);
            }
            Incoming = Item;
        }
        return {};
    }

    FString Execute(UWorld* World)
    {
        if (Outgoing.IsEmpty() && !Incoming.IsSet())
        {
            return {};
        }
        if (FLevelUtils::IsLevelLocked(World->PersistentLevel))
        {
            return TEXT("请先解锁主关卡，再切换布景。");
        }
        TWeakObjectPtr<ULevel> Previous = World->GetCurrentLevel();
        if (!Outgoing.IsEmpty())
        {
            TArray<ULevel*> Levels;
            for (const FScenePlacement& Item : Outgoing)
            {
                auto* Host = FLevelUtils::FindStreamingLevel(World, Item.Package);
                if (!Host || !Host->GetLoadedLevel())
                {
                    return TEXT("场景状态发生变化，请稍后重试。");
                }
                Levels.Add(Host->GetLoadedLevel());
            }
            // RemoveLevelsFromWorld may clear undo references. Never wrap this in a transaction.
            GEditor->SelectNone(true, true, false);
            if (!UEditorLevelUtils::RemoveLevelsFromWorld(MoveTemp(Levels), true, false))
            {
                return TEXT("卸载被编辑器阻止，已取消切换。");
            }
            for (const FScenePlacement& Item : Outgoing)
            {
                Item.Write(*World->GetWorldSettings());
            }
        }
        FString Error;
        if (Incoming.IsSet() && !Incoming->Load(World))
        {
            bool bRestored = true;
            for (const FScenePlacement& Item : Outgoing)
            {
                if (auto* Old = Item.Load(World))
                {
                    UEditorLevelUtils::SetLevelVisibility(Old->GetLoadedLevel(), Item.bWasVisible, false,
                        ELevelVisibilityDirtyMode::DontModify);
                }
                else
                {
                    bRestored = false;
                }
            }
            Error = bRestored ? TEXT("加载失败，已恢复原有场景。") : TEXT("场景加载失败，部分布景未能恢复，请检查输出日志。");
        }
        ULevel* Current = Previous.Get();
        UEditorLevelUtils::MakeLevelCurrent(Current && Current->GetWorld() == World ? Current : World->PersistentLevel.Get(), true);
        World->MarkPackageDirty();
        return Error;
    }
};
}
