#include "VPSceneSwitch.h"

namespace VPForeground
{
int32 NestedOwner(const ULevelStreaming* Stream)
{
    if (!Stream) return 0;
    for (FString Key : Stream->Keywords)
    {
        int32 Id = 0;
        if (Key.RemoveFromStart(TEXT("VPForeground.Nested.")) && Key.Len() <= 9 &&
            LexTryParseString(Id, *Key) && Id > 0 && Key == FString::FromInt(Id)) return Id;
    }
    return 0;
}

TArray<ULevelStreaming*> NestedStreams(UWorld* World, int32 Slot)
{
    TArray<ULevelStreaming*> Result;
    if (World && Slot > 0)
    {
        for (ULevelStreaming* Stream : World->GetStreamingLevels())
        {
            if (NestedOwner(Stream) == Slot) Result.Add(Stream);
        }
    }
    return Result;
}

namespace
{
bool IsProtected(UWorld* World, FName Package)
{
    const FString Name = FPackageName::GetShortName(Package);
    return Package.IsNone() || Package == World->GetOutermost()->GetFName()
        || Name == TEXT("YY_LED_Rig") || Name == TEXT("YY_LED_Content");
}

FString Snapshot(UWorld* World, ULevelStreaming* Stream, FScenePlacement& Item, bool bLeaving)
{
    const FString Name = FPackageName::GetShortName(Item.Package);
    ULevel* Level = Stream->GetLoadedLevel();
    if (!Level || Stream->GetClass() != ULevelStreamingAlwaysLoaded::StaticClass()
        || Level->IsPersistentLevel() || Level->GetOutermost()->GetFName() != Item.Package
        || Level->GetWorld() != World || Stream->HasAnyFlags(RF_Transient)
        || NestedOwner(Stream) != (Item.bNested ? Item.Slot : 0))
    {
        return FString::Printf(TEXT("请检查 %s 是否是已就绪的常驻美术子关卡。"), *Name);
    }
    if (bLeaving)
    {
        if (FLevelUtils::IsLevelLocked(Level) || HasUnsavedSceneWork(Level))
        {
            return FString::Printf(TEXT("%s 已锁定或有未保存修改。请先解锁或保存，再切换。"), *Name);
        }
        if (!Stream->EditorStreamingVolumes.IsEmpty() || Stream->Keywords.Num() != (Item.bNested ? 1 : 0)
            || Stream->GetPriority() != 0 || !Stream->LODPackageNames.IsEmpty()
            || Stream->bIsStatic || Stream->bClientOnlyVisible || Stream->bShouldBlockOnLoad
            || Stream->bShouldBlockOnUnload || !IsMapAvailable(Item.Package))
        {
            return FString::Printf(TEXT("%s 有额外流送设置或缺少磁盘文件，已保留当前场景。"), *Name);
        }
    }
    Item.Transform = Stream->LevelTransform;
    Item.Color = Stream->LevelColor;
    Item.Folder = Stream->GetFolderPath();
    Item.bWasVisible = Level->bIsVisible;
    if (!Item.Transform.IsValid() || (!Item.bNested && Item.Encode().Len() >= NAME_SIZE))
        return FString::Printf(TEXT("无法保存 %s 的位置，已取消切换。"), *Name);
    return {};
}

bool Detach(UWorld* World, const TArray<FScenePlacement>& Items)
{
    if (Items.IsEmpty()) return true;
    TArray<ULevel*> Levels;
    for (const FScenePlacement& Item : Items)
    {
        auto* Host = FLevelUtils::FindStreamingLevel(World, Item.Package);
        if (!Host || !Host->GetLoadedLevel() || HasUnsavedSceneWork(Host->GetLoadedLevel())
            || FLevelUtils::IsLevelLocked(Host->GetLoadedLevel())) return false;
        Levels.Add(Host->GetLoadedLevel());
    }
    GEditor->SelectNone(true, true, false);
    return UEditorLevelUtils::RemoveLevelsFromWorld(MoveTemp(Levels), true, false);
}

// UE streams only the requested world's persistent level. Walk the source
// worlds' saved descriptors, materialising their visible children as siblings
// on the editor host. GetWorld() on a loaded level would return the host.
FString LoadTree(UWorld* World, const FScenePlacement& Root, bool bKeepRoot, const TSet<FName>& Roots,
    TArray<FScenePlacement>& Added, int32& Count)
{
    if (!bKeepRoot)
    {
        if (FLevelUtils::FindStreamingLevel(World, Root.Package) || !Root.Load(World))
            return FString::Printf(TEXT("无法加载布景 %s。"), *Root.Package.ToString());
        Added.Add(Root);
    }
    TArray<FScenePlacement> Queue{Root};
    TMap<FName, FTransform> Visited;
    Visited.Add(Root.Package, Root.Transform);
    for (int32 Index = 0; Index < Queue.Num(); ++Index)
    {
        const FScenePlacement Parent = Queue[Index];
        auto* Host = FLevelUtils::FindStreamingLevel(World, Parent.Package);
        ULevel* Level = Host ? Host->GetLoadedLevel() : nullptr;
        UWorld* Source = Level ? Cast<UWorld>(Level->GetOuter()) : nullptr;
        if (!Source || Source == World)
            return FString::Printf(TEXT("无法读取 %s 的子关卡。"), *Parent.Package.ToString());
        // Evaluate the editor eye, not ShouldBeLoaded or a dynamic layer's runtime default.
        for (ULevelStreaming* Child : Source->GetStreamingLevels())
        {
            if (!IsValid(Child) || Child->HasAnyFlags(RF_Transient) || !Child->GetShouldBeVisibleInEditor()) continue;
            FScenePlacement Item;
            Item.Slot = Root.Slot;
            Item.bNested = true;
            Item.Package = Child->GetWorldAssetPackageFName();
            Item.Transform = Child->LevelTransform * Parent.Transform;
            Item.Color = Child->LevelColor;
            Item.Folder = Child->GetFolderPath();
            const FString Path = Item.Package.ToString();
            if (IsProtected(World, Item.Package) || Roots.Contains(Item.Package))
                return FString::Printf(TEXT("子关卡 %s 与主关卡、常驻层或已登记布景重复。"), *Path);
            if (const auto* Existing = Visited.Find(Item.Package))
            {
                if (!Existing->Equals(Item.Transform, 0.001))
                    return FString::Printf(TEXT("子关卡 %s 有多处不同摆放，不能作为同一流送层加载。"), *Path);
                continue;
            }
            if (!Item.Transform.IsValid() || !IsMapAvailable(Item.Package) || ULevel::GetIsLevelPartitionedFromPackage(Item.Package))
                return FString::Printf(TEXT("无法加载子关卡 %s，请检查位置、地图文件、Git LFS 和世界分区。"), *Path);
            Visited.Add(Item.Package, Item.Transform);
            if (auto* Existing = FLevelUtils::FindStreamingLevel(World, Item.Package))
            {
                if (NestedOwner(Existing) != Root.Slot || !Existing->GetLoadedLevel())
                    return FString::Printf(TEXT("子关卡 %s 已由其他关卡使用，未接管。"), *Path);
                if (!Existing->LevelTransform.Equals(Item.Transform, 0.001))
                    return FString::Printf(TEXT("%s 的位置已变。请先卸载布景再切回，以重新对齐。"), *Path);
            }
            else
            {
                if (!Item.Load(World))
                    return FString::Printf(TEXT("加载子关卡 %s 失败。"), *Path);
                Added.Add(Item);
            }
            Queue.Add(Item);
            ++Count;
        }
    }
    return {};
}
}

FString FSceneSwitch::Prepare(UWorld* World, int32 Slot, FName Package, ULevelStreaming* Host, bool bTarget)
{
    if (Seen.Contains(Package) || IsProtected(World, Package))
        return FString::Printf(TEXT("场景绑定重复或指向常驻层，已取消切换。%s"), *Package.ToString());
    Seen.Add(Package);
    FScenePlacement Item;
    Item.Slot = Slot;
    Item.Package = Package;
    if (Host)
    {
        const FString Issue = Snapshot(World, Host, Item, !bTarget);
        if (!Issue.IsEmpty()) return Issue;
        if (!bTarget) Outgoing.Add(Item);
    }
    else if (bTarget)
    {
        if (!IsMapAvailable(Package))
            return FString::Printf(TEXT("无法读取场景 %s，请先检查地图路径和 Git LFS 下载。"), *Package.ToString());
        if (!Item.Read(*World->GetWorldSettings()))
            return FString::Printf(TEXT("缺少 %s 的位置记录。请在 Levels 中添加并确认位置后再切换。"), *Package.ToString());
    }
    if (bTarget)
    {
        Incoming = Item;
        bKeepRoot = Host != nullptr;
        if (bKeepRoot) return {}; // Also supports repairing a pre-upgrade set in place.
    }
    for (ULevelStreaming* Child : NestedStreams(World, Slot))
    {
        FScenePlacement Nested;
        Nested.Slot = Slot;
        Nested.Package = Child->GetWorldAssetPackageFName();
        Nested.bNested = true;
        if (IsProtected(World, Nested.Package) || Outgoing.ContainsByPredicate(
            [&](const FScenePlacement& Other){ return Other.Package == Nested.Package; }))
            return TEXT("随布景加载的关卡与已有层重复，已停止切换。");
        const FString Issue = Snapshot(World, Child, Nested, true);
        if (!Issue.IsEmpty()) return Issue;
        Outgoing.Add(Nested);
    }
    return {};
}

FString FSceneSwitch::Execute(UWorld* World)
{
    if (Outgoing.IsEmpty() && !Incoming.IsSet()) return {};
    if (FLevelUtils::IsLevelLocked(World->PersistentLevel)) return TEXT("请先解锁主关卡，再切换布景。");
    TWeakObjectPtr<ULevel> Previous = World->GetCurrentLevel();
    if (!Detach(World, Outgoing)) return TEXT("卸载被编辑器阻止，已取消切换。");

    FString Error;
    TArray<FScenePlacement> Added;
    NestedCount = 0;
    if (Incoming.IsSet()) Error = LoadTree(World, *Incoming, bKeepRoot, Seen, Added, NestedCount);
    if (Error.IsEmpty())
    {
        for (const FScenePlacement& Item : Outgoing)
            if (!Item.bNested) Item.Write(*World->GetWorldSettings());
    }
    else
    {
        // Never remove an independently loaded stream, even if its package was requested.
        bool bRestored = Detach(World, Added);
        for (const FScenePlacement& Item : Outgoing)
        {
            if (!FLevelUtils::FindStreamingLevel(World, Item.Package))
            {
                if (auto* Old = Item.Load(World))
                {
                    UEditorLevelUtils::SetLevelVisibility(Old->GetLoadedLevel(), Item.bWasVisible, false,
                        ELevelVisibilityDirtyMode::DontModify);
                    continue;
                }
            }
            bRestored = false;
        }
        Error += bRestored ? TEXT("已保留原有布景。") : TEXT("部分关卡未能恢复，请检查 Levels 和输出日志。");
    }
    if (!Outgoing.IsEmpty() || !Added.IsEmpty())
    {
        ULevel* Current = Previous.Get();
        UEditorLevelUtils::MakeLevelCurrent(Current && Current->GetWorld() == World ? Current : World->PersistentLevel.Get(), true);
        World->MarkPackageDirty();
    }
    return Error;
}
}
