#include "VPSceneCatalog.h"

#include "AssetRegistry/AssetData.h"
#include "ContentBrowserDataSubsystem.h"
#include "ContentBrowserModule.h"
#include "Framework/Application/SlateApplication.h"
#include "IContentBrowserDataModule.h"
#include "IContentBrowserSingleton.h"
#include "LevelInstance/LevelInstanceSubsystem.h"
#include "ScopedTransaction.h"
#include "VPSceneSwitch.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SWindow.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "VPSceneCatalog"

namespace VPForeground
{
namespace
{
constexpr TCHAR MapKey[] = TEXT("VPForeground.Level.");
constexpr TCHAR LabelKey[] = TEXT("VPForeground.SceneName.");
constexpr TCHAR RemovedKey[] = TEXT("VPForeground.Removed.");

FString RemovedPrefix(int32 Slot)
{
    return FString::Printf(TEXT("%s%d:"), RemovedKey, Slot);
}

FString LabelPrefix(int32 Slot)
{
    return FString::Printf(TEXT("%s%d:"), LabelKey, Slot);
}

FString ReadTag(UWorld* World, const FString& Prefix)
{
    auto* Settings = World && World->PersistentLevel ? World->GetWorldSettings(false, false) : nullptr;
    if (Settings)
    {
        for (FName Tag : Settings->Tags)
        {
            FString Value = Tag.ToString();
            if (Value.RemoveFromStart(Prefix)) return Value;
        }
    }
    return {};
}

bool IsContentMap(FName Package, FName Host)
{
    const FString Path = Package.ToString();
    const FString ShortName = FPackageName::GetShortName(Package);
    return Package != Host && Path.StartsWith(TEXT("/Game/"))
        && ShortName != TEXT("YY_LED_Rig") && ShortName != TEXT("YY_LED_Content")
        && FPackageName::IsValidLongPackageName(Path);
}
}

FString LevelPrefix(int32 Slot)
{
    return FString::Printf(TEXT("%s%d:"), MapKey, Slot);
}

FName BoundPackage(UWorld* World, int32 Slot)
{
    return FName(*ReadTag(World, LevelPrefix(Slot)));
}

TArray<int32> SceneSlots(UWorld* World, TMap<int32, FName>* Removed)
{
    TArray<int32> Result{1, 2, 3, 4};
    if (Removed) Removed->Reset();
    auto* Settings = World && World->PersistentLevel ? World->GetWorldSettings(false, false) : nullptr;
    if (!Settings) return Result;
    for (FName Tag : Settings->Tags)
    {
        FString Value = Tag.ToString();
        const bool bRemoved = Value.RemoveFromStart(RemovedKey);
        if (!bRemoved && !Value.RemoveFromStart(MapKey) && !Value.RemoveFromStart(LabelKey)) continue;
        FString Id;
        int32 Slot = 0;
        if (Value.Split(TEXT(":"), &Id, nullptr) && Id.Len() <= 9 && LexTryParseString(Slot, *Id)
            && Slot > 0 && Id == FString::FromInt(Slot))
        {
            if (bRemoved)
            {
                // The original four slots exist even on maps with no tags.
                Result.Remove(Slot);
                if (Removed) Removed->Add(Slot, FName(*Value.Mid(Id.Len() + 1)));
            }
            else if (Slot > 4) Result.AddUnique(Slot);
        }
    }
    Result.Sort();
    return Result;
}

FString SceneLabel(UWorld* World, int32 Slot)
{
    FString Label = ReadTag(World, LabelPrefix(Slot));
    return Label.IsEmpty() ? SlotLabel(Slot, BoundPackage(World, Slot)) : Label;
}

FString CatalogEditIssue(UWorld* World)
{
    if (!IsValid(World) || !GEditor || World != GEditor->GetEditorWorldContext().World()
        || GEditor->PlayWorld || GEditor->IsPlayingSessionInEditor() || GIsTransacting || UE::IsSavingPackage()
        || !World->PersistentLevel || !World->GetWorldSettings(false, false)
        || FLevelUtils::IsLevelLocked(World->PersistentLevel))
    {
        return TEXT("请先退出播放，确认主关卡可编辑后重试。");
    }
    if (auto* System = World->GetSubsystem<ULevelInstanceSubsystem>(); System && System->GetEditingLevelInstance())
    {
        return TEXT("请先退出关卡实例编辑。");
    }
    return {};
}

void RemoveSceneEntryTags(UWorld* World, int32 Slot)
{
    AWorldSettings* Settings = World->GetWorldSettings();
    const FString Map = LevelPrefix(Slot);
    const FString Label = LabelPrefix(Slot);
    const FString Removed = RemovedPrefix(Slot);
    const FName Package = BoundPackage(World, Slot);
    const FScopedTransaction Transaction(LOCTEXT("DeleteEntry", "删除 VP 布景入口"));
    Settings->Modify();
    Settings->Tags.RemoveAll([&](FName Tag)
    {
        const FString Value = Tag.ToString();
        return Value.StartsWith(Map) || Value.StartsWith(Label) || Value.StartsWith(Removed);
    });
    // Reserve the number and last placement for this map's props and screen bindings.
    Settings->Tags.Add(FName(*(Removed + Package.ToString())));
    Settings->MarkPackageDirty();
}

FString SaveSceneEntry(UWorld* World, int32 Slot, FName Package, FString Label, int32& SavedSlot)
{
    SavedSlot = 0;
    const FString Issue = CatalogEditIssue(World);
    if (!Issue.IsEmpty()) return Issue;
    Label.TrimStartAndEndInline();
    if (Label.IsEmpty() || Label.Len() > 64 || Label.Contains(TEXT("\n")) || Label.Contains(TEXT("\r")))
    {
        return TEXT("请填写 1 至 64 个字符的场景名称。");
    }
    TMap<int32, FName> Removed;
    const TArray<int32> Slots = SceneSlots(World, &Removed);
    const bool bAdd = Slot == 0;
    if (!bAdd && !Slots.Contains(Slot)) return TEXT("场景列表已改变，请重新打开。");
    for (int32 Id : Slots)
    {
        if (bAdd && !Package.IsNone() && BoundPackage(World, Id) == Package)
            return FString::Printf(TEXT("此关卡已在列表中，编号 %02d。"), Id);
        if (Id != Slot && Label.Equals(SceneLabel(World, Id), ESearchCase::IgnoreCase))
            return TEXT("已有同名场景，请换一个显示名称。");
    }

    FScenePlacement Placement;
    if (bAdd)
    {
        if (!IsContentMap(Package, World->GetOutermost()->GetFName()))
            return TEXT("请选择工程内的美术子关卡，主关卡和 LED 常驻层不能作为布景。");
        if (!IsMapAvailable(Package))
            return TEXT("无法读取关卡，请先保存地图并检查 Git LFS 下载。");
        if (ULevel::GetIsLevelPartitionedFromPackage(Package))
            return TEXT("世界分区地图无法作为普通流送子关卡加载，请选择非分区地图。");

        int32 Last = Slots.IsEmpty() ? 4 : FMath::Max(4, Slots.Last());
        for (const auto& Old : Removed) Last = FMath::Max(Last, Old.Key);
        const int32* Previous = Removed.FindKey(Package);
        Slot = Previous ? *Previous : Last + 1;
        Placement.Slot = Slot;
        Placement.Package = Package;
        // Match the production origin of the four existing sets, not the
        // movable camera/screen or the physical studio at the world origin.
        Placement.Transform.SetTranslation(FVector(100000.0, 0.0, 0.0));
        if (Previous) Placement.Read(*World->GetWorldSettings());
        if (ULevelStreaming* Stream = FLevelUtils::FindStreamingLevel(World, Package))
        {
            if (NestedOwner(Stream))
                return TEXT("这个子关卡已经随布景加载，不能重复登记。");
            FSceneSwitch Plan;
            const FString Problem = Plan.Prepare(World, Slot, Package, Stream, false);
            if (!Problem.IsEmpty()) return Problem;
            Placement = Plan.Outgoing[0];
        }
        if (Placement.Encode().Len() >= NAME_SIZE || Slot > 999999999)
            return TEXT("场景路径或编号过长，无法写入主关卡。");
    }
    AWorldSettings* Settings = World->GetWorldSettings();
    const FScopedTransaction Transaction(bAdd ? LOCTEXT("Add", "导入 VP 布景") : LOCTEXT("Rename", "修改 VP 布景名称"));
    Settings->Modify();
    if (bAdd)
    {
        const FString RemovedTag = RemovedPrefix(Slot);
        Settings->Tags.RemoveAll([&](FName Tag) { return Tag.ToString().StartsWith(RemovedTag); });
        Settings->Tags.Add(FName(*(LevelPrefix(Slot) + Package.ToString())));
        Placement.Write(*Settings);
    }
    const FString Prefix = LabelPrefix(Slot);
    Settings->Tags.RemoveAll([&](FName Tag) { return Tag.ToString().StartsWith(Prefix); });
    Settings->Tags.Add(FName(*(Prefix + Label)));
    Settings->MarkPackageDirty();
    SavedSlot = Slot;
    return {};
}

FSceneChoice ShowSceneDialog(UWorld* World, int32 Slot, const TSharedPtr<SWidget>& Parent)
{
    const bool bAdd = Slot == 0;
    const auto Window = SNew(SWindow)
        .Title(bAdd ? LOCTEXT("NewMap", "导入工程内关卡") : LOCTEXT("RenameMap", "修改布景显示名"))
        .ClientSize(bAdd ? FVector2D(760, 560) : FVector2D(540, 190))
        .SupportsMinimize(false).SupportsMaximize(false);
    const TWeakPtr<SWindow> WeakWindow(Window);
    const TWeakObjectPtr<UWorld> Host(World);
    const auto Choice = MakeShared<FSceneChoice>();
    const auto Package = MakeShared<FName>(bAdd ? NAME_None : BoundPackage(World, Slot));
    const auto Input = SNew(SEditableTextBox)
        .HintText(LOCTEXT("Hint", "选择关卡后可修改显示名"))
        .Text(bAdd ? FText::GetEmpty() : FText::FromString(SceneLabel(World, Slot)))
        .SelectAllTextWhenFocused(true);
    const auto Body = SNew(SVerticalBox);
    if (bAdd)
    {
        TSet<FName> Bound;
        for (int32 Id : SceneSlots(World)) Bound.Add(BoundPackage(World, Id));
        for (ULevelStreaming* Stream : World->GetStreamingLevels())
            if (NestedOwner(Stream)) Bound.Add(Stream->GetWorldAssetPackageFName());
        FAssetPickerConfig Config;
        Config.Filter.ClassPaths.Add(UWorld::StaticClass()->GetClassPathName());
        // SAssetPicker interprets PackagePaths as virtual content sources.
        // The same /Game mount can appear under /All/Game or /Game.
        Config.Filter.PackagePaths.Add(IContentBrowserDataModule::Get().GetSubsystem()
            ->ConvertInternalPathToVirtual(FName(TEXT("/Game"))));
        Config.Filter.bRecursivePaths = true;
        Config.SelectionMode = ESelectionMode::Single;
        Config.InitialAssetViewType = EAssetViewType::Column;
        Config.bAllowNullSelection = false;
        Config.bAllowRename = false;
        Config.bAllowDragging = false;
        Config.bCanShowFolders = false;
        Config.bFocusSearchBoxWhenOpened = true;
        Config.OnShouldFilterAsset = FOnShouldFilterAsset::CreateLambda(
            [Bound, Main = World->GetOutermost()->GetFName()](const FAssetData& Item)
            {
                return !IsContentMap(Item.PackageName, Main) || Bound.Contains(Item.PackageName)
                    || ULevel::GetIsLevelPartitionedFromAsset(Item);
            });
        Config.OnAssetSelected = FOnAssetSelected::CreateLambda([Package, Input](const FAssetData& Item)
        {
            *Package = Item.PackageName;
            Input->SetText(Item.IsValid() ? FText::FromName(Item.AssetName) : FText::GetEmpty());
            Input->SetError(FText::GetEmpty());
        });
        Config.OnAssetDoubleClicked = FOnAssetDoubleClicked::CreateLambda([Input](const FAssetData&)
        {
            FSlateApplication::Get().SetKeyboardFocus(Input, EFocusCause::SetDirectly);
        });
        auto& Browser = FModuleManager::LoadModuleChecked<FContentBrowserModule>("ContentBrowser").Get();
        Body->AddSlot().AutoHeight().Padding(0, 0, 0, 8)
        [
            SNew(STextBlock).AutoWrapText(true)
            .Text(LOCTEXT("PickerHint", "请选择普通关卡。切换时会一并加载源地图中可见的子关卡，保留各层相对位置。"))
        ];
        Body->AddSlot().FillHeight(1)[Browser.CreateAssetPicker(Config)];
    }
    else
    {
        Window->SetWidgetToFocusOnActivate(Input);
    }

    Body->AddSlot().AutoHeight().Padding(0, 10, 0, 10)
    [
        SNew(STextBlock).AutoWrapText(true).Text_Lambda([Package, bAdd]()
        {
            if (!Package->IsNone()) return FText::FromName(*Package);
            return bAdd ? LOCTEXT("SelectMap", "请在上方选择关卡，选中后可在这里核对路径。")
                        : LOCTEXT("NoMap", "仅修改列表中的显示名，原地图和引用保持不变。");
        })
    ];
    Body->AddSlot().AutoHeight()
    [
        SNew(SHorizontalBox)
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 12, 0)
        [ SNew(STextBlock).Text(LOCTEXT("Label", "场景名称")) ]
        + SHorizontalBox::Slot().FillWidth(1)[Input]
    ];
    Body->AddSlot().AutoHeight().Padding(0, 8, 0, 12)
    [
        SNew(STextBlock).AutoWrapText(true)
        .Text(bAdd ? LOCTEXT("Note", "加载后自动启用低负载软件 Lumen 预演，原地图保持不变。切换会卸载当前布景。保存主关卡后保留入口。")
                    : LOCTEXT("RenameNote", "名称保存在主关卡中，原关卡文件名保持不变。"))
    ];
    auto Submit = [Host, Slot, Input, Package, Choice, WeakWindow](bool bSwitch)
    {
        const FString Issue = SaveSceneEntry(Host.Get(), Slot, *Package, Input->GetText().ToString(), Choice->Slot);
        if (!Issue.IsEmpty())
        {
            Input->SetError(FText::FromString(Issue));
            return FReply::Handled();
        }
        Choice->bSwitch = bSwitch;
        if (const auto Pinned = WeakWindow.Pin()) Pinned->RequestDestroyWindow();
        return FReply::Handled();
    };
    const auto Buttons = SNew(SHorizontalBox);
    Buttons->AddSlot().AutoWidth()
    [
        SNew(SButton).ContentPadding(FMargin(14, 5))
        .Text(LOCTEXT("Cancel", "取消")).OnClicked_Lambda([WeakWindow]()
        {
            if (const auto Pinned = WeakWindow.Pin()) Pinned->RequestDestroyWindow();
            return FReply::Handled();
        })
    ];
    if (bAdd)
    {
        Buttons->AddSlot().AutoWidth().Padding(8, 0, 0, 0)
        [
            SNew(SButton).ContentPadding(FMargin(14, 5))
            .IsEnabled_Lambda([Package]() { return !Package->IsNone(); })
            .Text(LOCTEXT("Register", "仅添加")).OnClicked_Lambda([Submit]() { return Submit(false); })
        ];
    }
    Buttons->AddSlot().AutoWidth().Padding(8, 0, 0, 0)
    [
        SNew(SButton).ContentPadding(FMargin(14, 5))
        .ButtonStyle(FAppStyle::Get(), "PrimaryButton")
        .IsEnabled_Lambda([Package, bAdd]() { return !bAdd || !Package->IsNone(); })
        .Text(bAdd ? LOCTEXT("AndLoad", "添加并切换") : LOCTEXT("Confirm", "确认改名"))
        .OnClicked_Lambda([Submit, bAdd]() { return Submit(bAdd); })
    ];
    Body->AddSlot().AutoHeight().HAlign(HAlign_Right)[Buttons];
    Window->SetContent(SNew(SBorder).Padding(16)[Body]);
    FSlateApplication::Get().AddModalWindow(Window, Parent);
    return *Choice;
}
}

#undef LOCTEXT_NAMESPACE
