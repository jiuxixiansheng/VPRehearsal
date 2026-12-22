#include "Modules/ModuleManager.h"

#include "ActorGroupingUtils.h"
#include "Algo/AllOf.h"
#include "Components/DisplayClusterPreviewShareComponent.h"
#include "Components/LightComponentBase.h"
#include "Components/MeshComponent.h"
#include "Components/PointLightComponent.h"
#include "Components/StaticMeshComponent.h"
#include "DisplayClusterRootActor.h"
#include "Editor.h"
#include "Editor/GroupActor.h"
#include "Editor/UnrealEdEngine.h"
#include "EditorLevelUtils.h"
#include "FileHelpers.h"
#include "Framework/Application/SlateApplication.h"
#include "UnrealEdGlobals.h"
#include "Engine/LevelStreaming.h"
#include "Engine/PointLight.h"
#include "Engine/SkyLight.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/Selection.h"
#include "EngineUtils.h"
#include "Framework/Docking/TabManager.h"
#include "Framework/Notifications/NotificationManager.h"
#include "LevelInstance/LevelInstanceActor.h"
#include "GameFramework/WorldSettings.h"
#include "Containers/Ticker.h"
#include "DisplayClusterConfigurationTypes.h"
#include "LevelInstance/LevelInstanceSubsystem.h"
#include "LevelUtils.h"
#include "Misc/AutomationTest.h"
#include "Misc/MessageDialog.h"
#include "ScopedTransaction.h"
#include "HAL/IConsoleManager.h"
#include "Misc/ScopedSlowTask.h"
#include "VPSceneSwitch.h"
#include "VPSceneBudget.h"
#include "VPSceneCatalog.h"
#include "VPSequenceOrigins.h"
#include "VPPlaneNavigation.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/Layout/SWrapBox.h"
#include "ToolMenus.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Notifications/SNotificationList.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/STextBlock.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Layout/Children.h"
#include "SAssetSearchBox.h"
#include "SAssetView.h"
#endif

#define LOCTEXT_NAMESPACE "VPForegroundEditor"

namespace VPForeground
{
const FName TabName(TEXT("VPForegroundEditor"));
const FName StudioTag(TEXT("VPForeground.StudioScreen"));
const FString SourcePrefix(TEXT("VPForeground.Source."));
const FString PosePrefix(TEXT("VPForeground.Pose."));
const FString InstancePrefix(TEXT("VPForeground.Instance."));
const FString ScreenPrefix(TEXT("VPForeground.Screen."));

FName SlotTag(const FString& Prefix, int32 Slot)
{
    return FName(*(Prefix + FString::FromInt(Slot)));
}

FString SlotPosePrefix(int32 Slot)
{
    return PosePrefix + FString::FromInt(Slot) + TEXT(":");
}

void Report(const FString& Message, bool bSuccess = false)
{
    UE_LOG(LogTemp, Display, TEXT("VPScene %s | %s"), bSuccess ? TEXT("OK") : TEXT("Blocked"), *Message);
    if (IsRunningCommandlet())
    {
        return;
    }
    FNotificationInfo Info(FText::FromString(Message));
    Info.ExpireDuration = bSuccess ? 4.0f : 8.0f;
    if (const TSharedPtr<SNotificationItem> Item = FSlateNotificationManager::Get().AddNotification(Info))
    {
        Item->SetCompletionState(bSuccess ? SNotificationItem::CS_Success : SNotificationItem::CS_Fail);
    }
}

UWorld* GetWorld()
{
    if (!GEditor || GEditor->PlayWorld)
    {
        return nullptr;
    }
    return GEditor->GetEditorWorldContext().World();
}

TArray<AActor*> SelectedActors()
{
    TArray<AActor*> Actors;
    for (FSelectionIterator It(*GEditor->GetSelectedActors()); It; ++It)
    {
        if (AActor* Actor = Cast<AActor>(*It))
        {
            Actors.Add(Actor);
        }
    }
    return Actors;
}

bool IsForegroundLight(const AActor* Actor)
{
    if (Actor->IsA<ALight>() || Actor->IsA<ASkyLight>()) return true;
    // Include light-only blueprints. Mixed props keep their geometry.
    if (!Actor->FindComponentByClass<ULightComponentBase>()) return false;
    return TInlineComponentArray<UMeshComponent*>(Actor, /*bIncludeFromChildActors=*/true).IsEmpty();
}

// Run after PostEditMove, which may reconstruct a blueprint's components.
// Only descend into component-owned children, never attached source actors.
void ApplyStudioLighting(AActor* Copy)
{
    TInlineComponentArray<UMeshComponent*> Meshes(Copy, /*bIncludeFromChildActors=*/true);
    for (UMeshComponent* Mesh : Meshes)
    {
        const FLightingChannels& Channels = Mesh->LightingChannels;
        if (Channels.bChannel0 || Channels.bChannel1 || !Channels.bChannel2)
        {
            Mesh->Modify();
            Mesh->SetLightingChannels(false, false, true);
        }
    }

    // Keep built-in lamps attached but disable their illumination on the copy.
    TInlineComponentArray<ULightComponentBase*> Lights(Copy, /*bIncludeFromChildActors=*/true);
    for (ULightComponentBase* Light : Lights)
    {
        if (Light->bAffectsWorld)
        {
            Light->Modify();
            Light->bAffectsWorld = false;
            Light->MarkRenderStateDirty();
        }
    }
}

// Snapshot the whole attachment tree before UE's copy/paste changes the selection.
// GetAttachedActors appends uniquely, including when parent and child were both selected.
TArray<AActor*> ForegroundSources(const TArray<AActor*>& Selection)
{
    TArray<AActor*> Sources = Selection;
    for (AActor* Root : Selection)
    {
        if (IsValid(Root))
        {
            Root->GetAttachedActors(Sources, /*bResetArray=*/false, /*bRecursivelyIncludeAttachedActors=*/true);
        }
    }
    Sources.RemoveAll([](const AActor* Actor)
    {
        // Component-generated children travel with their owner. Group containers
        // are editor metadata, not additional props.
        return !IsValid(Actor) || Actor->IsChildActor() || Actor->IsA<AGroupActor>() || IsForegroundLight(Actor);
    });
    return Sources;
}

AActor* CopyForegroundActor(AActor* Source, ULevel* Destination)
{
    USceneComponent* Root = Source->GetRootComponent();
    USceneComponent* Parent = Root->GetAttachParent();
    const FName Socket = Root->GetAttachSocketName();
    const FTransform Relative = Root->GetRelativeTransform();

    TArray<AActor*> Copies;
    {
        // UE 5.8 imports CopyPasteId only while grouping is enabled. Mask this
        // actor's transient group pointer so selecting it cannot pull in siblings.
        TGuardValue<TObjectPtr<AActor>> GroupGuard(Source->GroupActor, nullptr);
        const bool bGrouping = UActorGroupingUtils::IsGroupingActive();
        UActorGroupingUtils::SetGroupingActive(true);
        UEditorLevelUtils::CopyActorsToLevel({Source}, Destination, false, false, true, &Copies);
        UActorGroupingUtils::SetGroupingActive(bGrouping);
    }

    // The text exporter temporarily detaches the source and can reattach to
    // its parent's default root instead of the original component.
    if (IsValid(Parent) && (Root->GetAttachParent() != Parent || Root->GetAttachSocketName() != Socket))
    {
        Root->AttachToComponent(Parent, FAttachmentTransformRules::KeepWorldTransform, Socket);
        Root->SetRelativeTransform(Relative);
    }
    return Copies.Num() == 1 && IsValid(Copies[0]) && Copies[0]->GetLevel() == Destination ? Copies[0] : nullptr;
}

template<typename ActorType, typename Predicate>
TArray<ActorType*> FindActors(UWorld* World, Predicate Matches)
{
    TArray<ActorType*> Result;
    for (TActorIterator<ActorType> It(World, ActorType::StaticClass(), EActorIteratorFlags::SkipPendingKill); It; ++It)
    {
        if (Matches(*It))
        {
            Result.Add(*It);
        }
    }
    return Result;
}

ALevelInstance* FindInstance(UWorld* World, int32 Slot)
{
    const FName Tag = SlotTag(InstancePrefix, Slot);
    auto Instances = FindActors<ALevelInstance>(World, [Tag](const ALevelInstance* Actor)
    {
        return Actor->ActorHasTag(Tag);
    });
    if (Slot == 1 && Instances.IsEmpty())
    {
        Instances = FindActors<ALevelInstance>(World, [](const ALevelInstance* Actor)
        {
            return Actor->GetWorldAsset().ToSoftObjectPath().GetLongPackageName() == TEXT("/Game/Maps/L_MansLab_Master")
                && !Actor->Tags.ContainsByPredicate([](FName Tag) { return Tag.ToString().StartsWith(InstancePrefix); });
        });
    }
    return Instances.Num() == 1 ? Instances[0] : nullptr;
}

ADisplayClusterRootActor* FindStudioScreen(UWorld* World)
{
    auto Screens = FindActors<ADisplayClusterRootActor>(World, [](const ADisplayClusterRootActor* Actor)
    {
        return Actor->ActorHasTag(StudioTag);
    });
    if (Screens.IsEmpty())
    {
        Screens = FindActors<ADisplayClusterRootActor>(World, [](const ADisplayClusterRootActor* Actor)
        {
            return Actor->GetActorLabel() == TEXT("YY_LED_Screen");
        });
    }
    return Screens.Num() == 1 ? Screens[0] : nullptr;
}

bool IsInInstance(ULevelInstanceSubsystem& Subsystem, const AActor& Actor, const ALevelInstance& Instance)
{
    bool bFound = false;
    Subsystem.ForEachLevelInstanceAncestors(&Actor, [&](const ILevelInstanceInterface* Owner)
    {
        bFound = Owner == &Instance;
        return !bFound;
    });
    return bFound;
}

struct FContentScene
{
    ULevel* Level = nullptr;
    ULevelStreaming* Host = nullptr;
    ALevelInstance* Instance = nullptr;
    TArray<ULevel*> Children;

    // Existing prop links use a GUID per scene. A pair of duplicated maps can
    // carry the same GUID, so never resolve an ambiguous child by iteration order.
    TMap<FGuid, AActor*> SourceIndex() const
    {
        TMap<FGuid, AActor*> Result;
        auto Index = [&](ULevel* Layer)
        {
            for (AActor* Actor : Layer->Actors)
            {
                if (!IsValid(Actor) || !Actor->GetActorGuid().IsValid()) continue;
                const FGuid Id = Actor->GetActorGuid();
                if (AActor** Previous = Result.Find(Id)) *Previous = nullptr;
                else Result.Add(Id, Actor);
            }
        };
        if (Level) Index(Level);
        for (ULevel* Child : Children) Index(Child);
        return Result;
    }
};

FContentScene ResolveScene(UWorld* World, int32 Slot)
{
    FContentScene Scene;
    const FName Package = BoundPackage(World, Slot);
    if (!Package.IsNone())
    {
        for (ULevelStreaming* Stream : World->GetStreamingLevels())
        {
            if (Stream && NestedOwner(Stream) == Slot && Stream->GetLoadedLevel())
                Scene.Children.Add(Stream->GetLoadedLevel());
            if (Stream && Stream->GetWorldAssetPackageFName() == Package)
            {
                Scene.Host = Stream;
                Scene.Level = Stream->GetLoadedLevel();
            }
        }
        return Scene;
    }
    Scene.Instance = FindInstance(World, Slot);
    if (Scene.Instance)
    {
        Scene.Level = World->GetSubsystem<ULevelInstanceSubsystem>()->GetLevelInstanceLevel(Scene.Instance);
        Scene.Host = FLevelUtils::FindStreamingLevel(Scene.Instance->GetLevel());
    }
    return Scene;
}

ADisplayClusterRootActor* FindContentScreen(UWorld* World, const FContentScene& Scene,
    ADisplayClusterRootActor* Studio, int32 Slot)
{
    const FName Tag = SlotTag(ScreenPrefix, Slot);
    auto Screens = FindActors<ADisplayClusterRootActor>(World, [Tag](const ADisplayClusterRootActor* Actor)
    {
        return Actor->ActorHasTag(Tag);
    });
    if (Screens.IsEmpty() && Scene.Level)
    {
        for (AActor* Actor : Scene.Level->Actors)
        {
            if (auto* Screen = Cast<ADisplayClusterRootActor>(Actor); IsValid(Screen) && Screen != Studio)
            {
                Screens.Add(Screen);
            }
        }
    }
    if (Screens.IsEmpty() && Studio)
    {
        // YuYan stores its shared remote render origin separately from the content geometry.
        const auto* Share = Studio->FindComponentByClass<UDisplayClusterPreviewShareComponent>();
        if (Share && Share->Mode == EDisplayClusterPreviewShareMode::PullActor)
        {
            auto* Source = Share->SourceNDisplayActor.Get();
            if (IsValid(Source) && Source->GetWorld() == World && Source != Studio)
            {
                return Source;
            }
        }
    }
    return Screens.Num() == 1 ? Screens[0] : nullptr;
}

FString LinkPrefix(int32 Slot)
{
    return SourcePrefix + FString::FromInt(Slot) + TEXT(":");
}

FGuid SourceId(const AActor& Actor, int32 Slot)
{
    FGuid Id;
    const FString Prefix = LinkPrefix(Slot);
    for (FName Tag : Actor.Tags)
    {
        const FString Value = Tag.ToString();
        if (Value.StartsWith(Prefix) && FGuid::ParseExact(Value.RightChop(Prefix.Len()), EGuidFormats::Digits, Id))
        {
            return Id;
        }
    }
    return {};
}

TOptional<FTransform> ReadSourcePose(const AActor& Actor, int32 Slot)
{
    const FString Prefix = SlotPosePrefix(Slot);
    for (const FName Tag : Actor.Tags)
    {
        const FString Value = Tag.ToString();
        if (Value.StartsWith(Prefix))
        {
            FTransform Pose;
            if (Pose.InitFromString(Value.RightChop(Prefix.Len())) && !Pose.ContainsNaN())
            {
                return Pose;
            }
        }
    }
    return {};
}

FTransform ToStudio(const FTransform& PoseInInstance, const FTransform& InstanceTransform,
    FTransform ContentFrame, FTransform StudioFrame)
{
    const FTransform SourcePose = PoseInInstance * InstanceTransform;
    ContentFrame.RemoveScaling();
    StudioFrame.RemoveScaling();
    return SourcePose.GetRelativeTransform(ContentFrame) * StudioFrame;
}

void UpdateTransform(AActor& Actor, const FTransform& Transform)
{
    if (Actor.GetActorTransform().Equals(Transform, 0.00001))
    {
        return;
    }
    Actor.Modify();
    if (USceneComponent* Root = Actor.GetRootComponent())
    {
        Root->Modify();
    }
    Actor.SetActorTransform(Transform, false, nullptr, ETeleportType::TeleportPhysics);
    Actor.PostEditMove(true);
    Actor.MarkPackageDirty();
}

void SetTag(AActor& Actor, FName Tag, bool bEnabled)
{
    if (Actor.ActorHasTag(Tag) == bEnabled)
    {
        return;
    }
    Actor.Modify();
    if (bEnabled)
    {
        Actor.Tags.Add(Tag);
    }
    else
    {
        Actor.Tags.Remove(Tag);
    }
    Actor.MarkPackageDirty();
}

TArray<AActor*> StudioProps(UWorld* World, int32 Slot)
{
    TArray<AActor*> Result;
    for (AActor* Actor : World->PersistentLevel->Actors)
    {
        if (IsValid(Actor) && !Actor->Tags.IsEmpty()
            && (SourceId(*Actor, Slot).IsValid() || ReadSourcePose(*Actor, Slot).IsSet()))
        {
            Result.Add(Actor);
        }
    }
    return Result;
}

enum class ERemovalScope { Selected, CurrentScene };

bool ConfirmClear(const FText& Message)
{
    return FMessageDialog::Open(EAppMsgType::YesNo, EAppReturnType::No, Message,
        LOCTEXT("ClearTitle", "清空当前场景前景")) == EAppReturnType::Yes;
}

bool ConfirmRemoveScene(const FText& Message)
{
    return FMessageDialog::Open(EAppMsgType::YesNo, EAppReturnType::No, Message,
        LOCTEXT("RemoveSceneTitle", "删除布景入口")) == EAppReturnType::Yes;
}

// Only a source GUID identifies a copy. A legacy pose can belong to a moved original.
bool IsLinkedCopy(const AActor& Prop, int32 Slot)
{
    if (!SourceId(Prop, Slot).IsValid()) return false;
    int32 Links = 0;
    for (FName Tag : Prop.Tags)
    {
        const FString Value = Tag.ToString();
        if (Value.StartsWith(PosePrefix)) return false;
        if (Value.StartsWith(SourcePrefix)) ++Links;
    }
    return Links == 1;
}

// Only remove session exclusions that this plugin added. The user's saved Hide List remains independent.
using FHiddenActors = TMap<TWeakObjectPtr<UDisplayClusterConfigurationData>, TSet<TSoftObjectPtr<AActor>>>;

void ApplyExclusions(FHiddenActors& Owned, const FHiddenActors& Desired)
{
    for (auto& Entry : Owned)
    {
        if (auto* Config = Entry.Key.Get())
        {
            const auto* Keep = Desired.Find(Entry.Key);
            for (const auto& Ref : Entry.Value)
            {
                if (!Keep || !Keep->Contains(Ref))
                {
                    Config->StageSettings.HideList.AutoAddedActors.Remove(Ref);
                }
            }
        }
    }
    FHiddenActors Next;
    for (const auto& Entry : Desired)
    {
        if (auto* Config = Entry.Key.Get())
        {
            auto& List = Config->StageSettings.HideList.AutoAddedActors;
            const auto* Previous = Owned.Find(Entry.Key);
            for (const auto& Ref : Entry.Value)
            {
                if (!List.Contains(Ref) || (Previous && Previous->Contains(Ref)))
                {
                    List.AddUnique(Ref);
                    Next.FindOrAdd(Entry.Key).Add(Ref);
                }
            }
        }
    }
    Owned = MoveTemp(Next);
}
}

class FVPForegroundEditorModule final : public IModuleInterface
{
public:
    void StartupModule() override
    {
        SceneCommand = IConsoleManager::Get().RegisterConsoleCommand(TEXT("VP.Scene"),
            TEXT("VP.Scene <number> loads a listed set. VP.Scene 0 unloads the sets and keeps the studio."),
            FConsoleCommandWithArgsDelegate::CreateRaw(this, &FVPForegroundEditorModule::RunSceneCommand));
        if (IsRunningCommandlet())
        {
            return;
        }
        SequenceOrigins.Start();
        NavCommand = IConsoleManager::Get().RegisterConsoleCommand(TEXT("VP.NavCheck"),
            TEXT("Check the editor navigation sources around the YuYan moving teleport floor."),
            FConsoleCommandDelegate::CreateLambda([this]() { PlaneNavigation.Report(VPForeground::GetWorld()); }));
        TickHandle = FTSTicker::GetCoreTicker().AddTicker(
            FTickerDelegate::CreateRaw(this, &FVPForegroundEditorModule::Tick), 0.2f);
        FEditorDelegates::PostPIEStarted.AddRaw(this, &FVPForegroundEditorModule::OnPreviewStarted);
        FEditorDelegates::EndPIE.AddRaw(this, &FVPForegroundEditorModule::OnPreviewEnded);
        FGlobalTabmanager::Get()->RegisterNomadTabSpawner(VPForeground::TabName,
            FOnSpawnTab::CreateRaw(this, &FVPForegroundEditorModule::SpawnTab))
            .SetDisplayName(LOCTEXT("Tab", "VP 前景工具"))
            .SetMenuType(ETabSpawnerMenuType::Hidden);
        UToolMenus::RegisterStartupCallback(FSimpleMulticastDelegate::FDelegate::CreateRaw(
            this, &FVPForegroundEditorModule::RegisterMenu));
    }

    void ShutdownModule() override
    {
        IConsoleManager::Get().UnregisterConsoleObject(SceneCommand);
        if (!TickHandle.IsValid())
        {
            return;
        }
        FTSTicker::GetCoreTicker().RemoveTicker(TickHandle);
        SequenceOrigins.Stop();
        IConsoleManager::Get().UnregisterConsoleObject(NavCommand);
        PlaneNavigation.Reset();
        FEditorDelegates::PostPIEStarted.RemoveAll(this);
        FEditorDelegates::EndPIE.RemoveAll(this);
        PreviewBudget.Reset();
        EditorBudget.Reset();
        VPForeground::ApplyExclusions(OwnedExclusions, {});
        if (Tab.IsValid())
        {
            Tab.Pin()->RequestCloseTab();
        }
        UToolMenus::UnRegisterStartupCallback(this);
        UToolMenus::UnregisterOwner(this);
        FGlobalTabmanager::Get()->UnregisterNomadTabSpawner(VPForeground::TabName);
    }

private:
    friend class FVPForegroundLinkTest;
    friend class FVPSceneImportTest;
    friend class FVPNestedSceneTest;
    IConsoleObject* SceneCommand = nullptr;
    IConsoleObject* NavCommand = nullptr;
    VPForeground::FPlaneNavigation PlaneNavigation;
    VPForeground::FSequenceOrigins SequenceOrigins;
    VPForeground::FSceneBudget EditorBudget;
    VPForeground::FSceneBudget PreviewBudget;
    FTSTicker::FDelegateHandle TickHandle;
    VPForeground::FHiddenActors OwnedExclusions;
    TMap<TWeakObjectPtr<AActor>, FTransform> LastSourcePoses;
    bool bUpdating = false;
    int32 ActiveSlot = 1;
    int32 BindingSlot = 1;
    TWeakObjectPtr<UWorld> LastWorld;
    TWeakPtr<SDockTab> Tab;
    TWeakPtr<SVerticalBox> SceneRows;
    TWeakPtr<SWrapBox> BindingRows;
    TArray<int32> DisplayedSlots;

    // Editor-only visibility is transient. Do not let props for detached sets
    // reappear on reopening the map or when PIE duplicates the persistent level.
    static void HideDetachedProps(UWorld* EditorWorld, UWorld* PropsWorld)
    {
        using namespace VPForeground;
        if (!EditorWorld || !PropsWorld || !PropsWorld->PersistentLevel)
        {
            return;
        }
        TMap<int32, FName> Removed;
        TArray<int32> Slots = SceneSlots(EditorWorld, &Removed);
        for (const auto& Entry : Removed) Slots.Add(Entry.Key);
        for (int32 Slot : Slots)
        {
            const FName Package = BoundPackage(EditorWorld, Slot);
            if (Removed.Contains(Slot) || (!Package.IsNone() && !FLevelUtils::FindStreamingLevel(EditorWorld, Package)))
            {
                for (AActor* Prop : StudioProps(PropsWorld, Slot))
                {
                    if (EditorWorld == PropsWorld)
                    {
                        Prop->SetIsTemporarilyHiddenInEditor(true);
                    }
                    else
                    {
                        Prop->SetActorHiddenInGame(true);
                        Prop->SetActorEnableCollision(false);
                    }
                }
            }
        }
    }

    void OnPreviewStarted(bool)
    {
        if (GEditor && GEditor->PlayWorld)
        {
            PreviewBudget.Update(GEditor->GetEditorWorldContext().World(), GEditor->PlayWorld);
            HideDetachedProps(GEditor->GetEditorWorldContext().World(), GEditor->PlayWorld);
        }
    }

    void OnPreviewEnded(bool)
    {
        PreviewBudget.Reset();
    }

    void ReadActiveSlot(UWorld* World)
    {
        ActiveSlot = 0;
        BindingSlot = 0;
        if (!World || !World->PersistentLevel || !World->GetWorldSettings(false, false))
        {
            LastWorld.Reset();
            return;
        }
        LastWorld = World;
        HideDetachedProps(World, World);
        for (int32 Index : VPForeground::SceneSlots(World))
        {
            if (!BindingSlot) BindingSlot = Index;
            const auto Scene = VPForeground::ResolveScene(World, Index);
            if (Scene.Level && Scene.Level->bIsVisible)
            {
                ActiveSlot = BindingSlot = Index;
                break;
            }
        }
    }

    void RunSceneCommand(const TArray<FString>& Args)
    {
        int32 Requested = -1;
        if (Args.Num() == 1 && !Args[0].IsEmpty() && Args[0].Len() <= 9
            && Algo::AllOf(Args[0], [](TCHAR Ch) { return FChar::IsDigit(Ch); })
            && LexTryParseString(Requested, *Args[0])
            && (Requested == 0 || VPForeground::SceneSlots(VPForeground::GetWorld()).Contains(Requested)))
        {
            SwitchScene(Requested);
            return;
        }
        VPForeground::Report(TEXT("请输入列表中的场景编号。VP.Scene 0 可卸载全部布景。"));
    }

    UWorld* GetEditingWorld()
    {
        UWorld* World = VPForeground::GetWorld();
        if (!World)
        {
            VPForeground::Report(TEXT("请退出运行或模拟后，在主地图的编辑器里操作。"));
            return nullptr;
        }
        if (LastWorld.Get() != World)
        {
            ReadActiveSlot(World);
        }
        return World;
    }

    void RegisterMenu()
    {
        FToolMenuOwnerScoped Owner(this);
        UToolMenu* Menu = UToolMenus::Get()->ExtendMenu("LevelEditor.MainMenu.Tools");
        Menu->FindOrAddSection("VirtualProduction").AddMenuEntry(
            VPForeground::TabName, LOCTEXT("Open", "VP 前景工具"),
            LOCTEXT("OpenTip", "打开前景联动、对齐和子关卡切换工具。"), FSlateIcon(),
            FUIAction(FExecuteAction::CreateLambda([]()
            {
                FGlobalTabmanager::Get()->TryInvokeTab(VPForeground::TabName);
            })));
    }

    void EditSceneEntry(int32 Slot)
    {
        using namespace VPForeground;
        UWorld* World = GetEditingWorld();
        if (!World || bUpdating) return;
        if (FLevelUtils::IsLevelLocked(World->PersistentLevel))
        {
            Report(TEXT("请先解锁主关卡。"));
            return;
        }
        const FSceneChoice Choice = ShowSceneDialog(World, Slot, Tab.Pin());
        if (!Choice.Slot || World != GetWorld()) return;
        RebuildRows(SceneSlots(World));
        if (!Slot) BindingSlot = Choice.Slot;
        if (Choice.bSwitch)
        {
            // Level unloading may clear undo history. Registration is already
            // complete, so a blocked switch leaves an entry the user can retry.
            SwitchScene(Choice.Slot);
            return;
        }
        Report(FString::Printf(TEXT("已%s %02d  %s。保存主关卡后保留。"),
            Slot ? TEXT("改名") : TEXT("添加"), Choice.Slot, *SceneLabel(World, Choice.Slot)), true);
    }

    void RemoveSceneEntry(int32 Slot, TFunctionRef<bool(const FText&)> Confirm = VPForeground::ConfirmRemoveScene)
    {
        using namespace VPForeground;
        UWorld* World = GetEditingWorld();
        if (!World || bUpdating || IsGarbageCollecting() || IsEngineExitRequested()) return;
        const FString Issue = CatalogEditIssue(World);
        if (!Issue.IsEmpty()) return Report(Issue);
        const TArray<int32> Slots = SceneSlots(World);
        if (!Slots.Contains(Slot)) return Report(TEXT("布景列表已改变，请重新选择。"));
        const FName Package = BoundPackage(World, Slot);
        if (Package.IsNone() && ResolveScene(World, Slot).Instance)
            return Report(TEXT("此编号绑定旧版关卡实例，请先在主关卡处理实例绑定。"));
        if (!Package.IsNone() && Slots.ContainsByPredicate([&](int32 Id)
            { return Id != Slot && BoundPackage(World, Id) == Package; }))
            return Report(TEXT("此地图绑定了多个编号，请先检查绑定。"));

        TGuardValue<bool> Guard(bUpdating, true);
        const FString Label = SceneLabel(World, Slot);
        const int32 Children = NestedStreams(World, Slot).Num();
        const bool bLoaded = !Package.IsNone() && (FLevelUtils::FindStreamingLevel(World, Package) || Children);
        const int32 Copies = StudioProps(World, Slot).Num();
        FString Prompt = FString::Printf(TEXT("从列表中删除 %02d「%s」吗？"), Slot, *Label);
        if (!Package.IsNone()) Prompt += TEXT("\n") + Package.ToString();
        if (bLoaded) Prompt += TEXT("\n\n此布景及其附属子关卡将卸载，可能清空编辑器的撤销历史。");
        if (Copies) Prompt += FString::Printf(TEXT("\n将隐藏并保留 %d 个棚内前景，再次导入同一地图可恢复关联。"), Copies);
        Prompt += TEXT("\n\n保留原始关卡文件及其他布景。保存主关卡后生效。");
        if (!Confirm(FText::FromString(Prompt))) return;

        // A modal dialog runs its own event loop. Revalidate before changing the world.
        if (GetWorld() != World || !CatalogEditIssue(World).IsEmpty() || !SceneSlots(World).Contains(Slot)
            || BoundPackage(World, Slot) != Package || SceneLabel(World, Slot) != Label
            || StudioProps(World, Slot).Num() != Copies)
            return Report(TEXT("布景状态已变化，已取消删除。"));
        ULevelStreaming* Stream = Package.IsNone() ? nullptr : FLevelUtils::FindStreamingLevel(World, Package);
        if (bLoaded != bool(Stream || Children) || Children != NestedStreams(World, Slot).Num())
            return Report(TEXT("加载状态已变化，请重新确认。"));
        if (bLoaded)
        {
            // Only unload the chosen row. SwitchScene(0) would detach other sets too.
            FSceneSwitch Plan;
            const FString Problem = Plan.Prepare(World, Slot, Package, Stream, false);
            if (!Problem.IsEmpty()) return Report(Problem);
            ApplyExclusions(OwnedExclusions, {});
            LastSourcePoses.Reset();
            const FString Error = Plan.Execute(World);
            if (!Error.IsEmpty())
            {
                ReadActiveSlot(World);
                Refresh(World);
                return Report(Error);
            }
        }
        RemoveSceneEntryTags(World, Slot);
        if (ActiveSlot == Slot) ReadActiveSlot(World);
        else HideDetachedProps(World, World);
        RebuildRows(SceneSlots(World));
        Refresh(World);
        GEditor->RedrawLevelEditingViewports();
        Report(FString::Printf(TEXT("已删除布景入口「%s」，原地图已保留。请保存主关卡。"), *Label), true);
    }

    void RebuildRows(const TArray<int32>& Slots)
    {
        const auto Switches = SceneRows.Pin();
        const auto BindingSlots = BindingRows.Pin();
        if (!Slots.Contains(BindingSlot)) BindingSlot = Slots.IsEmpty() ? 0 : Slots[0];
        if (ActiveSlot && !Slots.Contains(ActiveSlot)) ActiveSlot = 0;
        if (!Switches || !BindingSlots || (DisplayedSlots == Slots && Switches->NumSlots() > 0)) return;
        DisplayedSlots = Slots;
        Switches->ClearChildren();
        BindingSlots->ClearChildren();
        if (Slots.IsEmpty())
        {
            Switches->AddSlot().AutoHeight().Padding(4, 8)
            [ SNew(STextBlock).Text(LOCTEXT("EmptySets", "暂无布景。点击「导入关卡」添加布景。")) ];
        }
        for (int32 Slot : Slots)
        {
            const auto SwitchButton = SNew(SButton)
                .ContentPadding(FMargin(9, 5))
                .IsEnabled_Lambda([this]() { return !bUpdating && VPForeground::GetWorld(); })
                .ToolTipText_Lambda([Slot]()
                {
                    UWorld* World = VPForeground::GetWorld();
                    const FName Package = World ? VPForeground::BoundPackage(World, Slot) : NAME_None;
                    return Package.IsNone() ? LOCTEXT("Legacy", "配置场景或切换已有实例")
                        : FText::FromString(Package.ToString() + TEXT("\n加载此布景及可见子关卡。再次点击可补载缺少的子关卡。"));
                })
                .OnClicked_Lambda([this, Slot]() { SwitchScene(Slot); return FReply::Handled(); })
                [
                    SNew(SHorizontalBox)
                    + SHorizontalBox::Slot().FillWidth(1)
                    [
                        SNew(STextBlock).OverflowPolicy(ETextOverflowPolicy::Ellipsis).Text_Lambda([Slot]()
                        {
                            return FText::FromString(FString::Printf(TEXT("%02d    %s"), Slot,
                                *VPForeground::SceneLabel(VPForeground::GetWorld(), Slot)));
                        })
                    ]
                    + SHorizontalBox::Slot().AutoWidth().Padding(12, 0, 0, 0)
                    [
                        SNew(STextBlock).Text_Lambda([this, Slot]()
                        {
                            UWorld* World = VPForeground::GetWorld();
                            if (!World) return LOCTEXT("Playing", "播放中");
                            const FName Package = VPForeground::BoundPackage(World, Slot);
                            if (Package.IsNone()) return ActiveSlot == Slot ? LOCTEXT("Current", "当前") : FText::GetEmpty();
                            ULevelStreaming* Stream = FLevelUtils::FindStreamingLevel(World, Package);
                            if (!Stream || !Stream->GetLoadedLevel()) return LOCTEXT("Off", "未加载");
                            if (!Stream->GetLoadedLevel()->bIsVisible) return LOCTEXT("Hidden", "已加载 · 隐藏");
                            const int32 Count = VPForeground::NestedStreams(World, Slot).Num();
                            return Count ? FText::Format(LOCTEXT("WithChildren", "●  已加载 · {0} 个子关卡"), Count)
                                : LOCTEXT("Visible", "●  已加载");
                        })
                    ]
                ];
            Switches->AddSlot().AutoHeight().Padding(0, 0, 0, 4)
            [
                SNew(SHorizontalBox)
                + SHorizontalBox::Slot().FillWidth(1)[SwitchButton]
                + SHorizontalBox::Slot().AutoWidth().Padding(5, 0, 0, 0)
                [
                    SNew(SButton).ContentPadding(FMargin(8, 5)).Text(LOCTEXT("RenameScene", "改名"))
                    .ToolTipText(LOCTEXT("LabelOnly", "仅修改面板显示名，保留关卡路径和前景关联。"))
                    .IsEnabled_Lambda([this]() { return !bUpdating && VPForeground::GetWorld(); })
                    .OnClicked_Lambda([this, Slot]() { EditSceneEntry(Slot); return FReply::Handled(); })
                ]
                + SHorizontalBox::Slot().AutoWidth().Padding(5, 0, 0, 0)
                [
                    SNew(SButton).ContentPadding(FMargin(8, 5)).Text(LOCTEXT("DeleteScene", "删除"))
                    .ToolTipText(LOCTEXT("DeleteSceneTip", "移除这个布景入口。已加载的布景会卸载，保留关卡文件和棚内前景。"))
                    .IsEnabled_Lambda([this]() { return !bUpdating && VPForeground::GetWorld(); })
                    .OnClicked_Lambda([this, Slot]() { RemoveSceneEntry(Slot); return FReply::Handled(); })
                ]
            ];
            BindingSlots->AddSlot().Padding(0, 0, 6, 4)
            [
                SNew(SButton)
                .Text_Lambda([this, Slot]()
                {
                    return FText::FromString(FString::Printf(TEXT("%d%s"), Slot,
                        BindingSlot == Slot ? TEXT("  ●") : TEXT("")));
                })
                .OnClicked_Lambda([this, Slot]()
                {
                    if (GetEditingWorld())
                    {
                        BindingSlot = Slot;
                    }
                    return FReply::Handled();
                })
            ];
        }

    }

    TSharedRef<SDockTab> SpawnTab(const FSpawnTabArgs&)
    {
        UWorld* World = VPForeground::GetWorld();
        if (LastWorld.Get() != World) ReadActiveSlot(World);
        const auto Switches = SNew(SVerticalBox);
        const auto BindingSlots = SNew(SWrapBox).UseAllottedSize(true);
        SceneRows = Switches;
        BindingRows = BindingSlots;
        DisplayedSlots.Reset();
        RebuildRows(VPForeground::SceneSlots(World));
        const auto Result = SNew(SDockTab).TabRole(ETabRole::NomadTab)
        [
            SNew(SBox).Padding(12.f)
            [
                SNew(SScrollBox)
                + SScrollBox::Slot()
                [
                SNew(SVerticalBox)
                + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 6)
                [
                    SNew(SHorizontalBox)
                    + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
                    [ SNew(STextBlock).Text(LOCTEXT("Sets", "切换布景")) ]
                    + SHorizontalBox::Slot().AutoWidth()
                    [
                        SNew(SButton).ButtonStyle(FAppStyle::Get(), "PrimaryButton")
                        .ContentPadding(FMargin(10, 5)).Text(LOCTEXT("ImportScene", "＋ 导入关卡…"))
                        .ToolTipText(LOCTEXT("ImportSceneTip", "从工程中选择地图并命名，追加到布景列表。"))
                        .IsEnabled_Lambda([this]() { return !bUpdating && VPForeground::GetWorld(); })
                        .OnClicked_Lambda([this]() { EditSceneEntry(0); return FReply::Handled(); })
                    ]
                ]
                + SVerticalBox::Slot().AutoHeight() [ Switches ]
                + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 6)
                [
                    SNew(SButton).Text(LOCTEXT("Unload", "仅保留摄影棚 · 卸载所有布景"))
                    .HAlign(HAlign_Center).ContentPadding(FMargin(8, 4))
                    .IsEnabled_Lambda([this]() { return !bUpdating && VPForeground::GetWorld(); })
                    .OnClicked_Lambda([this]() { SwitchScene(0); return FReply::Handled(); })
                ]
                + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 14)
                [
                    SNew(STextBlock).AutoWrapText(true)
                    .Text(LOCTEXT("Hint", "切换前请保存布景。卸载可能清空撤销历史。保存主关卡后，下次只载入保留的布景。"))
                ]
                + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 4)
                [
                    SNew(SButton).Text(LOCTEXT("Move", "创建或更新棚内副本"))
                    .ToolTipText(LOCTEXT("LinkTreeTip", "递归处理选中物体和所有挂接子物体，跳过灯光。父子同时选中只处理一次。"))
                    .OnClicked_Lambda([this]() { LinkSelected(); return FReply::Handled(); })
                ]
                + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 4)
                [
                    SNew(SButton).Text(LOCTEXT("Sync", "重新对齐当前场景的棚内前景"))
                    .OnClicked_Lambda([this]() { SyncForeground(); return FReply::Handled(); })
                ]
                + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 4)
                [
                    SNew(SButton).Text(LOCTEXT("Unlink", "取消选中前景"))
                    .ToolTipText(LOCTEXT("UnlinkTip", "选中当前布景的原件或棚内副本，可多选。只删除对应的棚内副本，保留原件。"))
                    .IsEnabled_Lambda([this]() { return !bUpdating && ActiveSlot && VPForeground::GetWorld(); })
                    .OnClicked_Lambda([this]() { RemoveForeground(VPForeground::ERemovalScope::Selected); return FReply::Handled(); })
                ]
                + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 14)
                [
                    SNew(SButton).Text(LOCTEXT("ClearScene", "清空当前场景前景"))
                    .ToolTipText(LOCTEXT("ClearSceneTip", "确认后删除当前加载布景的全部关联副本，保留原件和其他场景的前景。"))
                    .IsEnabled_Lambda([this]() { return !bUpdating && ActiveSlot && VPForeground::GetWorld(); })
                    .OnClicked_Lambda([this]() { RemoveForeground(VPForeground::ERemovalScope::CurrentScene); return FReply::Handled(); })
                ]
                + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 4)
                [
                    SNew(STextBlock).Text(LOCTEXT("BindingSlot", "配置场景编号"))
                ]
                + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 6) [ BindingSlots ]
                + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 4)
                [
                    SNew(SButton).Text(LOCTEXT("BindInstance", "绑定选中物体所在的子关卡或所选实例"))
                    .IsEnabled_Lambda([this]() { return !bUpdating && BindingSlot && VPForeground::GetWorld(); })
                    .OnClicked_Lambda([this]() { BindScene(); return FReply::Handled(); })
                ]
                + SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 4)
                [
                    SNew(SButton).Text(LOCTEXT("BindContent", "将选中的 nDisplay 设为此编号的远端屏"))
                    .IsEnabled_Lambda([this]() { return !bUpdating && BindingSlot && VPForeground::GetWorld(); })
                    .OnClicked_Lambda([this]() { BindScreen(false); return FReply::Handled(); })
                ]
                + SVerticalBox::Slot().AutoHeight()
                [
                    SNew(SButton).Text(LOCTEXT("BindStudio", "将选中的 nDisplay 设为摄影棚屏"))
                    .OnClicked_Lambda([this]() { BindScreen(true); return FReply::Handled(); })
                ]
                ]
            ]
        ];
        Tab = Result;
        return Result;
    }

    void BindScene()
    {
        using namespace VPForeground;
        UWorld* World = GetEditingWorld();
        if (!World || !SceneSlots(World).Contains(BindingSlot))
        {
            return;
        }
        const auto Selection = SelectedActors();
        if (Selection.IsEmpty() || FLevelUtils::IsLevelLocked(World->PersistentLevel))
        {
            Report(TEXT("请选择一个子关卡中的物体或关卡实例，主关卡需要可编辑。"));
            return;
        }
        ALevelInstance* Instance = Cast<ALevelInstance>(Selection[0]);
        ULevel* Level = Selection[0]->GetLevel();
        auto* Stream = FLevelUtils::FindStreamingLevel(Level);
        auto* Subsystem = World->GetSubsystem<ULevelInstanceSubsystem>();
        auto* Studio = FindStudioScreen(World);
        if (Subsystem->GetOwningLevelInstance(Level)
            || (Instance && (Selection.Num() != 1 || FLevelUtils::IsLevelLocked(Instance)))
            || (!Instance && (!Stream || (Studio && Studio->GetLevel() == Level))))
        {
            Report(TEXT("请在普通内容子关卡里选物体，或在实例编辑模式外选中实例本身。"));
            return;
        }
        for (AActor* Actor : Selection)
        {
            if (Actor->GetLevel() != Level)
            {
                Report(TEXT("请选择同一个内容子关卡中的物体。"));
                return;
            }
        }
        const FName Package = Instance ? NAME_None : Stream->GetWorldAssetPackageFName();
        if (NestedOwner(Stream)) return Report(TEXT("随布景加载的子关卡不能单独绑定。"));
        if ((Instance || BoundPackage(World, BindingSlot) != Package) && !NestedStreams(World, BindingSlot).IsEmpty())
            return Report(TEXT("请先卸载当前布景及其子关卡，再更换绑定。"));
        TMap<int32, FName> Removed;
        const TArray<int32> Slots = SceneSlots(World, &Removed);
        if (!Package.IsNone() && Removed.FindKey(Package))
            return Report(TEXT("请用「导入关卡」恢复该地图原有编号及前景关联。"));
        for (int32 Slot : Slots)
        {
            const auto Existing = ResolveScene(World, Slot);
            const bool bSame = Instance ? Existing.Instance == Instance : BoundPackage(World, Slot) == Package;
            if (Slot != BindingSlot && (bSame || (Stream && Existing.Host == Stream)))
            {
                Report(TEXT("这个实例或子关卡已由另一个编号使用。"));
                return;
            }
            if (Slot == BindingSlot && !bSame && !StudioProps(World, Slot).IsEmpty())
            {
                const bool bSameMap = !Instance && Existing.Instance
                    && Existing.Instance->GetWorldAsset().ToSoftObjectPath().GetLongPackageFName() == Package;
                if (!bSameMap)
                {
                    Report(TEXT("此编号已有棚内前景，请保留原来的源地图。"));
                    return;
                }
            }
        }
        const FName Tag = SlotTag(InstancePrefix, BindingSlot);
        const auto Previous = FindActors<ALevelInstance>(World, [Tag](const ALevelInstance* Actor)
        {
            return Actor->ActorHasTag(Tag);
        });
        for (auto* Actor : Previous)
        {
            if (Actor != Instance && FLevelUtils::IsLevelLocked(Actor))
            {
                Report(TEXT("旧的实例绑定在锁定关卡中。"));
                return;
            }
        }
        const FScopedTransaction Transaction(LOCTEXT("BindSceneTransaction", "绑定 VP 内容场景"));
        for (auto* Actor : Previous)
        {
            SetTag(*Actor, Tag, Actor == Instance);
        }
        AWorldSettings* Settings = World->GetWorldSettings();
        const FString Prefix = LevelPrefix(BindingSlot);
        const FName OldPackage = BoundPackage(World, BindingSlot);
        if (!OldPackage.IsNone() && OldPackage != Package)
        {
            SetTag(*Settings, FName(*(Prefix + OldPackage.ToString())), false);
        }
        if (Instance)
        {
            SetTag(*Instance, Tag, true);
        }
        else
        {
            SetTag(*Settings, FName(*(Prefix + Package.ToString())), true);
        }
        Report(FString::Printf(TEXT("场景 %d 已绑定到 %s"), BindingSlot,
            Instance ? *Instance->GetActorLabel() : *Package.ToString()), true);
    }

    void BindScreen(bool bStudio)
    {
        using namespace VPForeground;
        UWorld* World = GetEditingWorld();
        if (!World || (!bStudio && !SceneSlots(World).Contains(BindingSlot)))
        {
            return;
        }
        ULevelInstanceSubsystem* Subsystem = World->GetSubsystem<ULevelInstanceSubsystem>();
        const auto Selection = SelectedActors();
        auto* Screen = Selection.Num() == 1 ? Cast<ADisplayClusterRootActor>(Selection[0]) : nullptr;
        if (!Subsystem || !Screen)
        {
            Report(TEXT("请在大纲中只选中一个 nDisplay 根 Actor。"));
            return;
        }
        const FContentScene Scene = ResolveScene(World, BindingSlot);
        if ((bStudio && Subsystem->GetParentLevelInstance(Screen))
            || (!bStudio && (!Scene.Level || Screen == FindStudioScreen(World))))
        {
            Report(TEXT("请确认编号已绑定，并分别选择棚内屏和远端屏。"));
            return;
        }
        // An existing render rig may put the virtual screen beside the content instance.
        // If the screen belongs to an instance, it must belong to the designated one.
        auto CanWrite = [Subsystem](ADisplayClusterRootActor* Candidate)
        {
            const ILevelInstanceInterface* Parent = Subsystem->GetParentLevelInstance(Candidate);
            return !FLevelUtils::IsLevelLocked(Candidate) && (!Parent || Parent->IsEditing());
        };
        if ((!bStudio && Subsystem->GetParentLevelInstance(Screen) && (!Scene.Instance || !IsInInstance(*Subsystem, *Screen, *Scene.Instance)))
            || !CanWrite(Screen))
        {
            Report(TEXT("请在对应内容实例的编辑模式下选择远端屏，或选择对应的独立渲染原点。"));
            return;
        }
        const FName Tag = bStudio ? StudioTag : SlotTag(ScreenPrefix, BindingSlot);
        auto Previous = FindActors<ADisplayClusterRootActor>(World, [Tag, Screen](const ADisplayClusterRootActor* Actor)
        {
            return Actor != Screen && Actor->ActorHasTag(Tag);
        });
        for (ADisplayClusterRootActor* Candidate : Previous)
        {
            if (!CanWrite(Candidate))
            {
                Report(TEXT("旧的屏幕绑定在锁定关卡或未进入编辑模式的实例里。请先解除锁定。"));
                return;
            }
        }
        const FScopedTransaction Transaction(LOCTEXT("BindScreenTransaction", "绑定 VP 屏幕"));
        for (ADisplayClusterRootActor* Candidate : Previous)
        {
            SetTag(*Candidate, Tag, false);
        }
        SetTag(*Screen, Tag, true);
        Report(FString::Printf(TEXT("屏幕已绑定：%s"), *Screen->GetActorLabel()), true);
    }

    void SwitchScene(int32 Slot)
    {
        using namespace VPForeground;
        UWorld* World = GetEditingWorld();
        if (!World || !World->PersistentLevel || !World->GetWorldSettings(false, false))
        {
            return;
        }
        if (bUpdating || IsGarbageCollecting() || UE::IsSavingPackage() || GIsTransacting
            || IsEngineExitRequested() || GEditor->IsPlayingSessionInEditor())
        {
            Report(TEXT("编辑器忙，请退出播放并等待当前操作完成。"));
            return;
        }
        ULevelInstanceSubsystem* Subsystem = World->GetSubsystem<ULevelInstanceSubsystem>();
        if (Subsystem && Subsystem->GetEditingLevelInstance())
        {
            Report(TEXT("请先退出关卡实例的编辑模式，再切换场景。"));
            return;
        }

        TGuardValue<bool> Guard(bUpdating, true);
        if (Slot > 0 && BoundPackage(World, Slot).IsNone())
        {
            const FContentScene Legacy = ResolveScene(World, Slot);
            if (!Legacy.Instance)
            {
                Report(FString::Printf(TEXT("请先绑定场景 %d 的内容子关卡。"), Slot));
                return;
            }
        }

        FSceneSwitch Plan;
        for (int32 Index : SceneSlots(World))
        {
            const FName Package = BoundPackage(World, Index);
            if (!Package.IsNone())
            {
                const FString Problem = Plan.Prepare(World, Index, Package,
                    FLevelUtils::FindStreamingLevel(World, Package), Index == Slot);
                if (!Problem.IsEmpty())
                {
                    Report(Problem);
                    return;
                }
            }
        }
        if (Slot == 0 && Plan.Seen.IsEmpty())
        {
            Report(TEXT("主关卡没有绑定普通美术子关卡。"));
            return;
        }
        if (Plan.Outgoing.Num() || Plan.Incoming.IsSet())
        {
            FScopedSlowTask Task(1, LOCTEXT("Switching", "正在切换虚拍布景…"));
            if (!IsRunningCommandlet()) Task.MakeDialogDelayed(0.5f);
            Task.EnterProgressFrame();
            ApplyExclusions(OwnedExclusions, {});
            LastSourcePoses.Reset();
            const FString Problem = Plan.Execute(World);
            if (!Problem.IsEmpty())
            {
                ReadActiveSlot(World);
                Refresh(World);
                Report(Problem);
                return;
            }
        }

        // Resolve again after unloading. RemoveLevelsFromWorld may have collected all old actors.
        const FContentScene Target = Slot ? ResolveScene(World, Slot) : FContentScene{};
        if (Slot && !Target.Level && !Target.Instance)
        {
            Report(TEXT("所选场景未加载，请检查绑定和输出日志。"));
            return;
        }
        GEditor->SelectNone(false, true, false);
        for (int32 Index : SceneSlots(World))
        {
            const FContentScene Scene = ResolveScene(World, Index);
            const bool bShow = Index == Slot;
            for (ULevelStreaming* Child : NestedStreams(World, Index))
            {
                if (ULevel* Level = Child->GetLoadedLevel(); Level && Level->bIsVisible != bShow)
                    UEditorLevelUtils::SetLevelVisibility(Level, bShow, false, ELevelVisibilityDirtyMode::DontModify);
            }
            if (Scene.Host && Scene.Host->GetLoadedLevel() && (bShow || Scene.Host != Target.Host)
                && Scene.Host->GetLoadedLevel()->bIsVisible != bShow)
            {
                UEditorLevelUtils::SetLevelVisibility(Scene.Host->GetLoadedLevel(), bShow, false,
                    ELevelVisibilityDirtyMode::DontModify);
            }
            if (IsValid(Scene.Instance))
            {
                Scene.Instance->SetIsTemporarilyHiddenInEditor(!bShow);
            }
            for (AActor* Prop : StudioProps(World, Index))
            {
                Prop->SetIsTemporarilyHiddenInEditor(!bShow);
            }
        }
        GEditor->NoteSelectionChange();
        GEditor->RedrawLevelEditingViewports();
        ActiveSlot = Slot;
        if (Slot) BindingSlot = Slot;
        Refresh(World);
        if (Plan.NestedCount)
            return Report(FString::Printf(TEXT("已加载 %s 和 %d 个可见子关卡。"), *SceneLabel(World, Slot), Plan.NestedCount), true);
        Report(Slot ? FString::Printf(TEXT("已切换到 %s"), *SceneLabel(World, Slot))
                    : TEXT("美术布景已卸载，摄影棚和拍摄设备已保留。"), true);
    }

    bool Tick(float)
    {
        if (!bUpdating && !IsGarbageCollecting() && !UE::IsSavingPackage() && !GIsTransacting && !IsEngineExitRequested())
        {
            if (UWorld* World = VPForeground::GetWorld(); World && World->PersistentLevel && World->GetWorldSettings(false, false))
            {
                if (LastWorld.Get() != World) ReadActiveSlot(World);
                if (SceneRows.IsValid()) RebuildRows(VPForeground::SceneSlots(World));
                PlaneNavigation.Update(World);
                SequenceOrigins.UpdateEditor(World);
                Refresh(World);
            }
        }
        return true;
    }

    // A change to the original prop updates its copy automatically. Screen-only changes
    // are applied to all copies together by the explicit alignment command.
    int32 Refresh(UWorld* World, int32 ForceSlot = 0)
    {
        using namespace VPForeground;
        TGuardValue<bool> Guard(bUpdating, true);
        if (!IsRunningCommandlet()) EditorBudget.Update(World, World);
        FHiddenActors Desired;
        TMap<TWeakObjectPtr<AActor>, FTransform> NextPoses;
        int32 Aligned = 0;
        for (int32 Slot : SceneSlots(World))
        {
            const auto Props = StudioProps(World, Slot);
            if (Props.IsEmpty())
            {
                continue;
            }
            const FContentScene Scene = ResolveScene(World, Slot);
            if (!Scene.Level)
            {
                continue;
            }
            auto* Studio = FindStudioScreen(World);
            auto* Content = FindContentScreen(World, Scene, Studio, Slot);
            if (!Studio || !Content || Studio == Content)
            {
                continue;
            }
            const auto Sources = Scene.SourceIndex();
            for (AActor* Prop : Props)
            {
                const FGuid Id = SourceId(*Prop, Slot);
                AActor* Source = Sources.FindRef(Id);
                if (IsForegroundLight(Prop)) continue;
                // nDisplay only enumerates each hidden actor's own primitives.
                // Include generated ChildActorComponents, but not independently
                // attached actors whose foreground link may have been removed.
                TArray<AActor*> Children;
                Prop->GetAllChildActors(Children);
                if (Source) Source->GetAllChildActors(Children);
                for (auto* Screen : { Studio, Content })
                {
                    if (auto* Config = Screen->GetConfigData())
                    {
                        auto& Hidden = Desired.FindOrAdd(Config);
                        Hidden.Add(Prop);
                        if (Source)
                        {
                            Hidden.Add(Source);
                        }
                        for (AActor* Child : Children) Hidden.Add(Child);
                    }
                }
                if (!Scene.Level->bIsVisible || FLevelUtils::IsLevelLocked(Prop))
                {
                    continue;
                }
                FTransform Pose;
                if (Source)
                {
                    Pose = Source->GetActorTransform();
                    NextPoses.Add(Prop, Pose);
                    const FTransform* Last = LastSourcePoses.Find(Prop);
                    if (ForceSlot != Slot && Last && Last->Equals(Pose, 0.00001))
                    {
                        if (IsLinkedCopy(*Prop, Slot)) ApplyStudioLighting(Prop);
                        continue;
                    }
                }
                else
                {
                    // Version 1 moved the original out of the instance and kept its starting transform.
                    const auto Original = ReadSourcePose(*Prop, Slot);
                    if (!Original.IsSet() || !Scene.Instance || ForceSlot != Slot)
                    {
                        continue;
                    }
                    Pose = Original.GetValue() * Scene.Instance->GetActorTransform();
                }
                const FTransform Target = ToStudio(Pose, FTransform::Identity,
                    Content->GetActorTransform(), Studio->GetActorTransform());
                UpdateTransform(*Prop, Target);
                if (IsLinkedCopy(*Prop, Slot))
                {
                    ApplyStudioLighting(Prop);
                }
                if (Slot == ForceSlot)
                {
                    ++Aligned;
                }
            }
        }
        LastSourcePoses = MoveTemp(NextPoses);
        ApplyExclusions(OwnedExclusions, Desired);
        return Aligned;
    }

    void LinkSelected()
    {
        using namespace VPForeground;
        UWorld* World = GetEditingWorld();
        if (!World)
        {
            return;
        }
        if (ActiveSlot == 0)
        {
            Report(TEXT("请先加载一个布景。"));
            return;
        }
        const FContentScene Scene = ResolveScene(World, ActiveSlot);
        auto* Studio = FindStudioScreen(World);
        auto* Content = FindContentScreen(World, Scene, Studio, ActiveSlot);
        if (!Scene.Level || !Scene.Level->bIsVisible || !Studio || !Content || Studio == Content
            || !Studio->GetConfigData() || !Content->GetConfigData())
        {
            Report(TEXT("请检查当前内容子关卡的可见性及两端的 nDisplay 绑定。"));
            return;
        }
        if (Scene.Instance && !World->GetSubsystem<ULevelInstanceSubsystem>()->IsEditingLevelInstance(Scene.Instance))
        {
            Report(TEXT("请进入 Edit Level Instance 选择内部道具。普通子关卡可直接选择。"));
            return;
        }
        const auto Selection = SelectedActors();
        if (Selection.IsEmpty() || FLevelUtils::IsLevelLocked(World->PersistentLevel))
        {
            Report(TEXT("请选中要添加的道具，并确认摄影棚主关卡可编辑。"));
            return;
        }
        const auto Sources = ForegroundSources(Selection);
        if (Sources.IsEmpty())
        {
            Report(TEXT("没有可复制的前景道具。灯光不会生成棚内副本。"));
            return;
        }
        const auto SourceIndex = Scene.SourceIndex();
        for (AActor* Actor : Sources)
        {
            if (!Actor->GetRootComponent() || !Actor->IsEditable() || Actor->HasAnyFlags(RF_Transient)
                || Actor->IsA<ADisplayClusterRootActor>() || Actor->IsA<ALevelInstance>() || Actor->IsA<AWorldSettings>()
                || SourceIndex.FindRef(Actor->GetActorGuid()) != Actor || FLevelUtils::IsLevelLocked(Actor))
            {
                Report(FString::Printf(TEXT("所选物体和挂接子物体必须是当前布景内可编辑的道具。请检查 %s。"),
                    *Actor->GetActorLabel()));
                return;
            }
        }

        TGuardValue<bool> Guard(bUpdating, true);
        const FScopedTransaction Transaction(LOCTEXT("LinkTransaction", "创建或更新 VP 棚内副本"));
        TSet<FGuid> Existing;
        for (AActor* Prop : StudioProps(World, ActiveSlot))
        {
            Existing.Add(SourceId(*Prop, ActiveSlot));
        }
        int32 Created = 0;
        int32 Failed = 0;
        for (AActor* Actor : Sources)
        {
            const FGuid Id = Actor->GetActorGuid();
            if (Existing.Contains(Id))
            {
                continue;
            }
            AActor* Prop = CopyForegroundActor(Actor, World->PersistentLevel);
            if (!Prop)
            {
                ++Failed;
                UE_LOG(LogTemp, Warning, TEXT("VP foreground: could not copy %s"), *Actor->GetPathName());
                continue;
            }
            Prop->DetachFromActor(FDetachmentTransformRules::KeepWorldTransform);
            SetTag(*Prop, FName(*(LinkPrefix(ActiveSlot) + Id.ToString(EGuidFormats::Digits))), true);
            Prop->SetActorLabel(FString::Printf(TEXT("VP_FG%d_%s"), ActiveSlot, *Actor->GetActorLabel()));
            Prop->SetIsTemporarilyHiddenInEditor(false);
            Existing.Add(Id);
            ++Created;
        }
        GEditor->SelectNone(false, true, false);
        for (AActor* Actor : Selection)
        {
            GEditor->SelectActor(Actor, true, false);
        }
        GEditor->NoteSelectionChange();
        Refresh(World, ActiveSlot);
        GEditor->RedrawLevelEditingViewports();
        Report(FString::Printf(TEXT("场景 %d：新建 %d 个副本，更新 %d 个，失败 %d 个。"),
            ActiveSlot, Created, Sources.Num() - Created - Failed, Failed), Failed == 0);
    }

    void RemoveForeground(VPForeground::ERemovalScope Scope,
        TFunctionRef<bool(const FText&)> Confirm = VPForeground::ConfirmClear)
    {
        using namespace VPForeground;
        UWorld* World = GetEditingWorld();
        if (!World || !GUnrealEd || bUpdating || GIsTransacting || UE::IsSavingPackage()) return;
        if (!ActiveSlot || !World->PersistentLevel || FLevelUtils::IsLevelLocked(World->PersistentLevel))
        {
            Report(TEXT("请先加载布景，并确认摄影棚主关卡可以编辑。"));
            return;
        }
        const int32 Slot = ActiveSlot;
        const FContentScene Scene = ResolveScene(World, Slot);
        if (!Scene.Level || !Scene.Level->bIsVisible)
        {
            Report(TEXT("当前布景不可见，请先在前景工具中切换到要操作的场景。"));
            return;
        }

        const bool bClear = Scope == ERemovalScope::CurrentScene;
        TSet<AActor*> SelectedCopies;
        TSet<FGuid> SelectedSources;
        if (!bClear)
        {
            const auto SourceIndex = Scene.SourceIndex();
            for (AActor* Actor : SelectedActors())
            {
                if (SourceIndex.FindRef(Actor->GetActorGuid()) == Actor) SelectedSources.Add(Actor->GetActorGuid());
                if (Actor->GetLevel() == World->PersistentLevel) SelectedCopies.Add(Actor);
            }
            if (SelectedCopies.IsEmpty() && SelectedSources.IsEmpty())
            {
                Report(TEXT("请选中当前布景的前景原件或它的棚内副本。"));
                return;
            }
        }

        TArray<AActor*> Targets;
        const auto Props = StudioProps(World, Slot);
        int32 Protected = 0;
        for (AActor* Prop : Props)
        {
            if (!IsLinkedCopy(*Prop, Slot))
            {
                ++Protected;
                continue;
            }
            if (bClear || SelectedCopies.Contains(Prop) || SelectedSources.Contains(SourceId(*Prop, Slot)))
            {
                if (FLevelUtils::IsLevelLocked(Prop) || !GUnrealEd->CanDeleteActor(Prop))
                {
                    Report(FString::Printf(TEXT("棚内副本 %s 无法删除，本次操作已取消。"), *Prop->GetActorLabel()));
                    return;
                }
                Targets.Add(Prop);
            }
        }
        const FString Notice = Protected
            ? FString::Printf(TEXT(" 已保留 %d 个旧版或关联不明确的道具。"), Protected) : FString();
        if (Targets.IsEmpty())
        {
            Report(FString(bClear ? TEXT("当前场景没有可清空的棚内副本。") : TEXT("所选物体没有对应的当前场景副本。")) + Notice);
            return;
        }

        TGuardValue<bool> Guard(bUpdating, true);
        const FString Label = SceneLabel(World, Slot);
        if (bClear && !Confirm(FText::Format(LOCTEXT("ClearQuestion",
            "确定删除场景 {0}「{1}」的全部 {2} 个棚内副本吗？\n\n保留虚拟场景原件和其他场景的前景。{3}"),
            Slot, FText::FromString(Label), Targets.Num(), FText::FromString(Notice))))
        {
            return;
        }

        // Release only our preview references before UE checks for external references.
        ApplyExclusions(OwnedExclusions, {});
        {
            const FScopedTransaction Transaction(bClear ? LOCTEXT("ClearScene", "清空当前场景前景")
                : LOCTEXT("Unlink", "取消选中前景"));
            GUnrealEd->DeleteActors(Targets, World, GEditor->GetSelectedActors()->GetElementSelectionSet());
        }
        // UE may skip a referenced actor. Rebuild exclusions from the surviving links, including on cancellation.
        Refresh(World);
        GEditor->RedrawLevelEditingViewports();
        const int32 Removed = Props.Num() - StudioProps(World, Slot).Num();
        Report(FString::Printf(TEXT("「%s」已删除 %d / %d 个棚内副本。"), *Label, Removed, Targets.Num())
            + Notice, Removed == Targets.Num());
    }

    void SyncForeground()
    {
        using namespace VPForeground;
        if (UWorld* World = GetEditingWorld())
        {
            if (ActiveSlot == 0)
            {
                Report(TEXT("请先加载一个布景。"));
                return;
            }
            const FScopedTransaction Transaction(LOCTEXT("SyncTransaction", "按远端屏重新对齐 VP 前景"));
            const int32 Total = StudioProps(World, ActiveSlot).Num();
            const int32 Aligned = Refresh(World, ActiveSlot);
            GEditor->RedrawLevelEditingViewports();
            if (Aligned != Total || Total == 0)
            {
                Report(FString::Printf(TEXT("已对齐 %d / %d 个副本。请检查原件、场景可见性、屏幕绑定和关卡锁。"), Aligned, Total));
                return;
            }
            Report(FString::Printf(TEXT("场景 %d 已对齐 %d 个棚内道具。"), ActiveSlot, Aligned), true);
        }
    }
};

IMPLEMENT_MODULE(FVPForegroundEditorModule, VPForegroundEditor)

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVPForegroundAlignmentTest, "VP.ForegroundEditor.Alignment",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FVPForegroundAlignmentTest::RunTest(const FString& Parameters)
{
    const FTransform Instance(FVector(100000, 0, 0));
    const FTransform Pose(FVector(500, 100, 25));
    const FTransform Studio(FVector(10, 20, 30));
    FTransform Content(FVector(100200, 0, 0));
    const auto Map = [&]() { return VPForeground::ToStudio(Pose, Instance, Content, Studio); };

    TestTrue(TEXT("Initial position is relative to the corresponding screen"),
        Map().GetLocation().Equals(FVector(310, 120, 55)));
    Content.AddToTranslation(FVector(150, 0, 0));
    TestTrue(TEXT("Moving only the content screen changes the studio prop's screen offset"),
        Map().GetLocation().Equals(FVector(160, 120, 55)));
    Content.SetRotation(FRotator(0, 90, 0).Quaternion());
    const FTransform Rotated = Map();
    TestTrue(TEXT("Rotating only the content screen remaps position and rotation"),
        Rotated.GetLocation().Equals(FVector(110, -130, 55)) &&
        Rotated.GetRotation().Equals(FRotator(0, -90, 0).Quaternion()));
    Content.SetScale3D(FVector(3, 2, 1));
    TestTrue(TEXT("Screen scaling leaves the prop's centimeter offset and scale unchanged"),
        Map().Equals(Rotated));

    UWorld* World = VPForeground::GetWorld();
    if (World && World->GetOutermost()->GetName() == TEXT("/Game/VprodProject/Maps/Preview/YuYan_Total"))
    {
        auto* Subsystem = World->GetSubsystem<ULevelInstanceSubsystem>();
        const auto Scene = VPForeground::ResolveScene(World, 1);
        auto* StudioScreen = VPForeground::FindStudioScreen(World);
        TestFalse(TEXT("MansLab is bound to scene 1"), VPForeground::BoundPackage(World, 1).IsNone() && !Scene.Instance);
        if (Scene.Level
            && TestNotNull(TEXT("The studio nDisplay is available"), StudioScreen)
            && TestNotNull(TEXT("Level Instance subsystem is available"), Subsystem))
        {
            auto* ContentScreen = VPForeground::FindContentScreen(World, Scene, StudioScreen, 1);
            TestTrue(TEXT("The remote and studio nDisplay roots are distinct"), ContentScreen && ContentScreen != StudioScreen);
        }
    }
    return true;
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVPSceneImportTest, "VP.ForegroundEditor.SceneImport",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FVPSceneImportTest::RunTest(const FString& Parameters)
{
    using namespace VPForeground;
    UWorld* World = VPForeground::GetWorld();
    const FString Fixture(TEXT("/Game/VPQATest/ImportHost"));
    if (!FParse::Param(FCommandLine::Get(), TEXT("VPSceneImportTest")) || !FApp::IsUnattended()
        || !World || World->GetOutermost()->GetName() != Fixture || FString(FApp::GetProjectName()) != TEXT("HostProject"))
    {
        AddInfo(TEXT("Requires the disposable ImportHost fixture and -VPSceneImportTest."));
        return true;
    }
    auto& Module = FModuleManager::GetModuleChecked<FVPForegroundEditorModule>("VPForegroundEditor");
    const auto Panel = FGlobalTabmanager::Get()->TryInvokeTab(TabName);
    if (!TestTrue(TEXT("Open the switching panel"), Panel.IsValid())) return false;
    const FName Map(TEXT("/Game/VPQATest/ImportSet5"));
    const FName Sixth(TEXT("/Game/VPQATest/ImportSet6"));
    const auto Accept = [](const FText&) { return true; };
    int32 Id = 0;
    if (FParse::Param(FCommandLine::Get(), TEXT("VPCheckReopen")))
    {
        TestEqual(TEXT("Saved names survive restarting the editor"), SceneLabel(World, 5), FString(TEXT("大厅 · 夜")));
        TestEqual(TEXT("Remaining slots restored"), Module.DisplayedSlots.Num(), 8);
        TestTrue(TEXT("Deleted built-in and imported slots remain absent"),
            !Module.DisplayedSlots.Contains(1) && !Module.DisplayedSlots.Contains(6));
        TestEqual(TEXT("Restored active set"), Module.ActiveSlot, 10);
        TestTrue(TEXT("Restored set activates the preview budget"), Module.EditorBudget.IsActive());
        Module.RunSceneCommand({TEXT("5")});
        TestTrue(TEXT("Previously unloaded set remains usable"), ResolveScene(World, 5).Level != nullptr);
        TestTrue(TEXT("Reimport recovers the removed ID"),
            SaveSceneEntry(World, 0, Sixth, TEXT("重新导入"), Id).IsEmpty() && Id == 6);
        Module.SwitchScene(6);
        TestTrue(TEXT("Reimport preserves placement"), ResolveScene(World, 6).Host
            && ResolveScene(World, 6).Host->LevelTransform.GetLocation().Equals(FVector(100000, 420, 0)));
        for (int32 Slot : SceneSlots(World)) Module.RemoveSceneEntry(Slot, Accept);
        TestTrue(TEXT("No phantom slots after removing last set"), SceneSlots(World).IsEmpty()
            && Module.DisplayedSlots.IsEmpty() && Module.ActiveSlot == 0 && Module.BindingSlot == 0);
        TestTrue(TEXT("Empty list accepts an unrelated new map without reusing a slot"),
            SaveSceneEntry(World, 0, TEXT("/Game/VPQATest/VPSource"), TEXT("新场景"), Id).IsEmpty() && Id == 11);
        return true;
    }
    const auto OriginalTags = World->GetWorldSettings()->Tags;
    auto& Slate = FSlateApplication::Get();
    // Exercise the actual Slate list. Merely opening the modal and calling
    // SaveSceneEntry by package name would also pass with an empty picker.
    auto FindWidget = [](auto&& Self, const TSharedRef<SWidget>& Root, FName Type) -> TSharedPtr<SWidget>
    {
        if (Root->GetType() == Type) return Root;
        FChildren* Children = Root->GetChildren();
        for (int32 I = 0; I < Children->Num(); ++I)
        {
            if (auto Match = Self(Self, Children->GetChildAt(I), Type)) return Match;
        }
        return nullptr;
    };
    const double Deadline = FPlatformTime::Seconds() + 12.0;
    FName SearchTarget;
    bool bPickedMap = false;
    bool bCheckedWidgets = false;
    const auto CheckPicker = Slate.GetOnModalLoopTickEvent().AddLambda([&](float Delta)
    {
        const auto Modal = Slate.GetActiveModalWindow();
        if (!Modal) return;
        if (FPlatformTime::Seconds() >= Deadline)
        {
            Modal->RequestDestroyWindow();
            return;
        }
        const auto View = StaticCastSharedPtr<SAssetView>(FindWidget(FindWidget, Modal.ToSharedRef(), TEXT("SAssetView")));
        const auto Search = StaticCastSharedPtr<SAssetSearchBox>(FindWidget(FindWidget, Modal.ToSharedRef(), TEXT("SAssetSearchBox")));
        if (!bCheckedWidgets)
        {
            TestTrue(TEXT("Asset list widget exists"), View.IsValid());
            TestTrue(TEXT("Asset search widget exists"), Search.IsValid());
            bCheckedWidgets = true;
        }
        if (!View || !Search) return;
        // NullRHI automation may skip painting the modal and ticking its list.
        if (View->GetCachedGeometry().GetLocalSize().IsNearlyZero())
            View->Tick(FGeometry::MakeRoot(FVector2D(720, 330), FSlateLayoutTransform()), FSlateApplication::Get().GetCurrentTime(), Delta);
        View->AdjustActiveSelection(0);
        const auto Selected = View->GetSelectedAssets();
        if (Selected.Num() != 1) return;
        if (SearchTarget.IsNone())
        {
            SearchTarget = Selected[0].PackageName == Map ? FName(TEXT("/Game/VPQATest/ImportSet9")) : Map;
            View->ClearSelection();
            Search->SetText(FText::FromString(FPackageName::GetShortName(SearchTarget)));
        }
        else if (Selected[0].PackageName == SearchTarget)
        {
            bPickedMap = true;
            AddInfo(FString::Printf(TEXT("Selected map from search results: %s"), *SearchTarget.ToString()));
            Modal->RequestDestroyWindow();
        }
    });
    Module.EditSceneEntry(0);
    Slate.GetOnModalLoopTickEvent().Remove(CheckPicker);
    TestFalse(TEXT("Project map picker has selectable rows before searching"), SearchTarget.IsNone());
    TestTrue(TEXT("Search and select a nested project map in the picker"), bPickedMap);
    TestFalse(TEXT("Reject self"), SaveSceneEntry(World, 0, FName(*Fixture), TEXT("Self"), Id).IsEmpty());
    TestFalse(TEXT("Reject rig"), SaveSceneEntry(World, 0, TEXT("/Game/VPQATest/YY_LED_Rig"), TEXT("LED"), Id).IsEmpty());
    TestFalse(TEXT("Reject missing package"), SaveSceneEntry(World, 0, TEXT("/Game/VPQATest/Absent"), TEXT("X"), Id).IsEmpty());
    TestFalse(TEXT("Reject empty name"), SaveSceneEntry(World, 0, Map, TEXT("  "), Id).IsEmpty());
    TestTrue(TEXT("Cancel and validation preserve settings"), OriginalTags == World->GetWorldSettings()->Tags);
    for (int32 N = 5; N <= 10; ++N)
    {
        FName Package(*FString::Printf(TEXT("/Game/VPQATest/ImportSet%d"), N));
        const FString Issue = SaveSceneEntry(World, 0, Package, FString::Printf(TEXT("测试布景 %d"), N), Id);
        if (!TestTrue(*FString::Printf(TEXT("Register %d: %s"), N, *Issue), Issue.IsEmpty() && Id == N)) return false;
    }
    Module.Tick(0.2f);
    TestEqual(TEXT("Rows appended without reopening tab"), Module.DisplayedSlots.Num(), 10);
    TestTrue(TEXT("Registration alone loads nothing"), World->GetStreamingLevels().IsEmpty());
    TestFalse(TEXT("Unloaded scenes do not activate preview restrictions"), Module.EditorBudget.IsActive());
    TestFalse(TEXT("No duplicate map"), SaveSceneEntry(World, 0, Map, TEXT("New"), Id).IsEmpty());
    TestFalse(TEXT("No duplicate label"), SaveSceneEntry(World, 5, NAME_None, TEXT("测试布景 6"), Id).IsEmpty());
    TestTrue(TEXT("Rename by stable ID"), SaveSceneEntry(World, 5, NAME_None, TEXT("  大厅 · 夜  "), Id).IsEmpty());
    TestEqual(TEXT("Rename retains package"), BoundPackage(World, 5), Map);
    TestTrue(TEXT("Undo rename"), GEditor->UndoTransaction());
    TestEqual(TEXT("Undo restores display label"), SceneLabel(World, 5), FString(TEXT("测试布景 5")));
    TestTrue(TEXT("Redo rename"), GEditor->RedoTransaction());
    IConsoleVariable* SkySamples = IConsoleManager::Get().FindConsoleVariable(TEXT("r.RayTracing.SkyLight.SamplesPerPixel"));
    const int32 OriginalSamples = SkySamples ? SkySamples->GetInt() : -1;
    Module.SwitchScene(5);
    const FContentScene First = ResolveScene(World, 5);
    if (!TestNotNull(TEXT("Open newly added map"), First.Level)) return false;
    TestTrue(TEXT("Preview restrictions active on imported map"), Module.EditorBudget.IsActive());
    if (SkySamples) TestEqual(TEXT("No ray-traced skylight"), SkySamples->GetInt(), 0);
    TestTrue(TEXT("Match existing production offset"), First.Host->LevelTransform.GetLocation().Equals(FVector(100000, 0, 0)));
    Module.SwitchScene(0);
    TestTrue(TEXT("Unload new scene"), World->GetStreamingLevels().IsEmpty());
    TestFalse(TEXT("Studio alone releases the preview budget"), Module.EditorBudget.IsActive());
    if (SkySamples) TestEqual(TEXT("Restore previous skylight setting"), SkySamples->GetInt(), OriginalSamples);
    Module.SwitchScene(6);
    const auto Loaded = ResolveScene(World, 6);
    if (!TestNotNull(TEXT("Load set for removal"), Loaded.Level)) return false;
    const auto TagsBeforeCancel = World->GetWorldSettings()->Tags;
    Module.RemoveSceneEntry(6, [](const FText&) { return false; });
    TestTrue(TEXT("Cancel keeps the level and all bindings"), ResolveScene(World, 6).Level == Loaded.Level
        && World->GetWorldSettings()->Tags == TagsBeforeCancel);
    Loaded.Level->GetOutermost()->SetDirtyFlag(true);
    Module.RemoveSceneEntry(6, Accept);
    if (!TestTrue(TEXT("Unsaved work blocks removal"), ResolveScene(World, 6).Level == Loaded.Level
        && BoundPackage(World, 6) == Sixth)) return false;
    Loaded.Level->GetOutermost()->SetDirtyFlag(false);
    Module.RemoveSceneEntry(1, Accept);
    TestTrue(TEXT("Remove a default row without unloading the current set"),
        !SceneSlots(World).Contains(1) && ResolveScene(World, 6).Level == Loaded.Level && Module.ActiveSlot == 6);
    Loaded.Host->LevelTransform.SetTranslation(FVector(100000, 420, 0));
    Module.RemoveSceneEntry(6, Accept);
    TestTrue(TEXT("Removing loaded set unloads it and preserves the source file"),
        World->GetStreamingLevels().IsEmpty() && IsMapAvailable(Sixth) && BoundPackage(World, 6).IsNone()
        && !Module.DisplayedSlots.Contains(6) && Module.ActiveSlot == 0 && Module.BindingSlot != 6);
    TestTrue(TEXT("Undo recovers the detached entry"), GEditor->UndoTransaction() && BoundPackage(World, 6) == Sixth);
    TestTrue(TEXT("Redo removes the entry again"), GEditor->RedoTransaction() && !SceneSlots(World).Contains(6));
    Module.RunSceneCommand({TEXT("10")});
    TestTrue(TEXT("Two-digit slot loads alone"), ResolveScene(World, 10).Level && World->GetStreamingLevels().Num() == 1);
    TestTrue(TEXT("Persist fixture"), UEditorLoadingAndSavingUtils::SaveMap(World, Fixture));
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVPNestedSceneTest, "VP.ForegroundEditor.NestedScene",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FVPNestedSceneTest::RunTest(const FString& Parameters)
{
    using namespace VPForeground;
    UWorld* World = VPForeground::GetWorld();
    const FString Fixture(TEXT("/Game/VPQATest/ImportHost"));
    if (!FParse::Param(FCommandLine::Get(), TEXT("VPNestedSceneTest")) || !FApp::IsUnattended()
        || !World || World->GetOutermost()->GetName() != Fixture || FString(FApp::GetProjectName()) != TEXT("HostProject"))
    {
        AddInfo(TEXT("Requires disposable HostProject, ImportHost and -VPNestedSceneTest."));
        return true;
    }
    auto& Module = FModuleManager::GetModuleChecked<FVPForegroundEditorModule>("VPForegroundEditor");
    const FName Root(TEXT("/Game/VP/Maps/L_VP_LinHome_S03_D_OnSet"));
    const FName Other(TEXT("/Game/VPQATest/ImportSet5"));
    const FName City(TEXT("/Game/BedroomIndustrial/B2/CityGeometry_B2"));
    const FName Base(TEXT("/Game/CyberPunkMegapack/Maps/SubLevels/SubLevel_Lighting_Base"));
    const FName Sun(TEXT("/Game/CyberPunkMegapack/Maps/SubLevels/SubLevel_Lighting_Base_Directional"));
    const FName Camera(TEXT("/Game/CyberPunkMegapack/Maps/SubLevels/SubLevel_Lighting_Camera_15"));
    const TArray<FName> Visible{City, Base, Sun, Camera};
    auto CheckTree = [&]()
    {
        if (!TestTrue(TEXT("One scene with four visible sublevels"), NestedStreams(World, 5).Num() == 4
            && World->GetStreamingLevels().Num() == 5 && ResolveScene(World, 5).Level)) return false;
        for (const FName Package : Visible)
        {
            auto* Host = FLevelUtils::FindStreamingLevel(World, Package);
            if (!TestTrue(*FString::Printf(TEXT("Loaded child %s"), *Package.ToString()),
                Host && Host->GetLoadedLevel() && Host->GetLoadedLevel()->bIsVisible
                && NestedOwner(Host) == 5 && Host->LevelTransform.GetLocation().Equals(FVector(100000, 0, 0)))) return false;
            TestFalse(TEXT("Art level unmodified"), HasUnsavedSceneWork(Host->GetLoadedLevel()));
        }
        TestTrue(TEXT("Dynamic editor layer chosen over hidden AlwaysLoaded camera"),
            !FLevelUtils::FindStreamingLevel(World, FName(TEXT("/Game/CyberPunkMegapack/Maps/SubLevels/SubLevel_Lighting_Camera_01"))));
        TestTrue(TEXT("Nested sky and lighting receive the same preview budget"), Module.EditorBudget.IsActive());
        int32 Lights = 0, Meshes = 0;
        const auto Scene = ResolveScene(World, 5);
        const auto Sources = Scene.SourceIndex();
        for (ULevel* Child : Scene.Children)
        {
            for (AActor* Actor : Child->Actors)
            {
                if (!IsValid(Actor)) continue;
                if (Actor->FindComponentByClass<ULightComponentBase>()) ++Lights;
                if (Actor->IsA<AStaticMeshActor>() && Sources.FindRef(Actor->GetActorGuid()) == Actor) ++Meshes;
            }
        }
        AddInfo(FString::Printf(TEXT("Nested light actors: %d, usable static meshes: %d"), Lights, Meshes));
        TestTrue(TEXT("Actual light actors and city geometry reached the scene"), Lights > 0 && Meshes > 0);
        TestTrue(TEXT("Persistent level remains current"), World->GetCurrentLevel() == World->PersistentLevel);
        return true;
    };
    int32 Id = 0;
    if (!FParse::Param(FCommandLine::Get(), TEXT("VPCheckReopen")))
    {
        if (!TestTrue(TEXT("Register LinHome"), SaveSceneEntry(World, 0, Root, TEXT("LinHome"), Id).IsEmpty() && Id == 5))
            return false;
        TestTrue(TEXT("Register second set"), SaveSceneEntry(World, 0, Other, TEXT("Other"), Id).IsEmpty() && Id == 6);
        // Simulate a host saved with the old plugin: root present, no children.
        FScenePlacement Old;
        Old.Package = Root;
        Old.Slot = 5;
        if (!TestTrue(TEXT("Load old root"), Old.Read(*World->GetWorldSettings()) && Old.Load(World))) return false;
        UEditorLevelUtils::MakeLevelCurrent(World->PersistentLevel, true);
        Module.SwitchScene(5);
        if (!CheckTree()) return false;
        Module.SwitchScene(5);
        if (!CheckTree()) return false;
        TestFalse(TEXT("Child cannot be registered twice"), SaveSceneEntry(World, 0, City, TEXT("Child"), Id).IsEmpty());
        auto* Lighting = FLevelUtils::FindStreamingLevel(World, Camera)->GetLoadedLevel();
        Lighting->GetOutermost()->SetDirtyFlag(true);
        Module.SwitchScene(6);
        if (!TestTrue(TEXT("Unsaved lighting keeps whole scene loaded"), NestedStreams(World, 5).Num() == 4
            && !ResolveScene(World, 6).Level && ResolveScene(World, 5).Level)) return false;
        Lighting->GetOutermost()->SetDirtyFlag(false);
        Module.SwitchScene(6);
        TestTrue(TEXT("Unload all attached levels"), World->GetStreamingLevels().Num() == 1 && ResolveScene(World, 6).Level);
        Module.SwitchScene(5);
        if (!CheckTree()) return false;
        TestTrue(TEXT("Save QA host"), UEditorLoadingAndSavingUtils::SaveMap(World, Fixture));
        return true;
    }
    Module.Tick(0.2f);
    if (!CheckTree()) return false;
    Module.SwitchScene(0);
    TestTrue(TEXT("Unload all after reopening"), World->GetStreamingLevels().IsEmpty() && !Module.EditorBudget.IsActive());
    Module.SwitchScene(5);
    if (!CheckTree()) return false;
    Module.RemoveSceneEntry(5, [](const FText&){ return true; });
    TestTrue(TEXT("Removal includes all descendants and retains files"), World->GetStreamingLevels().IsEmpty()
        && !SceneSlots(World).Contains(5) && IsMapAvailable(Root) && IsMapAvailable(Camera));

    // Only modify in-memory descriptors of the disposable fixtures. Exercise a
    // second generation with a rotated parent and a failed, partial load.
    Module.SwitchScene(6);
    ULevel* FixtureLevel = ResolveScene(World, 6).Level;
    if (!TestNotNull(TEXT("Plain fixture loaded"), FixtureLevel)) return false;
    auto Append = [](ULevel* Parent, FName Package, const FTransform& Pose)
    {
        auto* Source = CastChecked<UWorld>(Parent->GetOuter());
        auto* Descriptor = NewObject<ULevelStreamingAlwaysLoaded>(Source);
        Descriptor->SetWorldAssetByPackageName(Package);
        Descriptor->LevelTransform = Pose;
        Source->AddStreamingLevel(Descriptor);
        return Descriptor;
    };
    const FName Middle(TEXT("/Game/VPQATest/ImportSet7"));
    const FName Leaf(TEXT("/Game/VPQATest/ImportSet8"));
    const FTransform ParentPose(FRotator(0, 90, 0), FVector(100, 200, 30));
    Append(FixtureLevel, Middle, ParentPose);
    Module.SwitchScene(6);
    auto* MiddleHost = FLevelUtils::FindStreamingLevel(World, Middle);
    if (!TestTrue(TEXT("Middle layer loads"), MiddleHost && MiddleHost->GetLoadedLevel())) return false;
    Append(MiddleHost->GetLoadedLevel(), Leaf, FTransform(FVector(30, 0, 10)));
    Module.SwitchScene(6);
    auto* LeafHost = FLevelUtils::FindStreamingLevel(World, Leaf);
    TestTrue(TEXT("Nested relative transform applied exactly once"), LeafHost && NestedOwner(LeafHost) == 6
        && LeafHost->LevelTransform.GetLocation().Equals(FVector(100100, 230, 40), 0.01)
        && LeafHost->LevelTransform.GetRotation().Equals(ParentPose.GetRotation(), 0.0001));
    const FName Partial(TEXT("/Game/VPQATest/ImportSet9"));
    Append(FixtureLevel, Partial, FTransform::Identity);
    Append(FixtureLevel, FName(TEXT("/Game/VPQATest/MissingNested")), FTransform::Identity);
    Module.SwitchScene(6);
    TestTrue(TEXT("A missing dependency undoes only this attempt"), !FLevelUtils::FindStreamingLevel(World, Partial)
        && NestedStreams(World, 6).Num() == 2 && ResolveScene(World, 6).Level == FixtureLevel);
    Module.SwitchScene(0);
    TestTrue(TEXT("All generations unload"), World->GetStreamingLevels().IsEmpty());
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVPForegroundLinkTest, "VP.ForegroundEditor.SublevelLink",
    EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FVPForegroundLinkTest::RunTest(const FString& Parameters)
{
    using namespace VPForeground;
    // Exercise the editor commands only in the explicitly requested disposable editor session.
    UWorld* World = VPForeground::GetWorld();
    if (!FParse::Param(FCommandLine::Get(), TEXT("VPForegroundSmokeTest")) || !FApp::IsUnattended()
        || !World || World->GetOutermost()->GetName() != TEXT("/Game/VprodProject/Maps/Preview/YuYan_Total"))
    {
        AddInfo(TEXT("Requires unattended YuYan_Total with -VPForegroundSmokeTest."));
        return true;
    }
    auto& Module = FModuleManager::GetModuleChecked<FVPForegroundEditorModule>("VPForegroundEditor");
    Module.GetEditingWorld();
    const auto Panel = FGlobalTabmanager::Get()->TryInvokeTab(TabName);
    if (!TestTrue(TEXT("Foreground panel opens"), Panel.IsValid())) return false;
    ADisplayClusterRootActor* Studio = FindStudioScreen(World);
    ADisplayClusterRootActor* Remote = FindContentScreen(World, ResolveScene(World, 1), Studio, 1);
    if (!TestNotNull(TEXT("Remote nDisplay"), Remote) || !TestNotNull(TEXT("Studio nDisplay"), Studio))
    {
        return false;
    }
    ULevel* Level = Remote->GetLevel();
    FActorSpawnParameters Spawn;
    Spawn.OverrideLevel = Level;
    AStaticMeshActor* Source = World->SpawnActor<AStaticMeshActor>(Spawn);
    Source->GetStaticMeshComponent()->SetStaticMesh(LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube")));
    Source->SetActorLocation(Remote->GetActorLocation() + FVector(200, 50, 15));
    GEditor->SelectNone(false, true, false);
    GEditor->SelectActor(Source, true, true);
    Module.BindingSlot = 4;
    Module.BindScene();
    Module.ActiveSlot = 4;
    if (!TestTrue(TEXT("An ordinary sublevel binds from its selected actor"), ResolveScene(World, 4).Level == Level))
    {
        return false;
    }
    Module.LinkSelected();
    Module.LinkSelected();
    const auto Copies = StudioProps(World, 4);
    if (!TestEqual(TEXT("One copy after linking twice"), Copies.Num(), 1))
    {
        return false;
    }
    AActor* Copy = Copies[0];
    UStaticMeshComponent* CopyMesh = Copy->FindComponentByClass<UStaticMeshComponent>();
    if (!TestNotNull(TEXT("Copied mesh"), CopyMesh)) return false;
    auto UsesStudioLighting = [](const UMeshComponent* Mesh)
    {
        const FLightingChannels& Channels = Mesh->LightingChannels;
        return !Channels.bChannel0 && !Channels.bChannel1 && Channels.bChannel2;
    };
    TestTrue(TEXT("Only the studio copy uses channel 2"), UsesStudioLighting(CopyMesh)
        && Source->GetStaticMeshComponent()->LightingChannels.bChannel0
        && !Source->GetStaticMeshComponent()->LightingChannels.bChannel2);
    CopyMesh->SetLightingChannels(true, true, false);
    Module.Tick(0.2f);
    TestTrue(TEXT("Reapply studio channels even at the same pose"), UsesStudioLighting(CopyMesh));
    TestTrue(TEXT("Original stays in the sublevel"), IsValid(Source) && Source->GetLevel() == Level);
    TestTrue(TEXT("Original and copy are excluded from nDisplay"),
        Remote->GetConfigData()->StageSettings.HideList.AutoAddedActors.Contains(Source)
        && Remote->GetConfigData()->StageSettings.HideList.AutoAddedActors.Contains(Copy));
    const FTransform Start = Copy->GetActorTransform();
    Source->AddActorWorldOffset(FVector(75, 30, 10));
    Source->SetActorRotation(FRotator(0, 40, 0));
    Module.Tick(0.2f);
    TestFalse(TEXT("Source movement updates the copy"), Copy->GetActorTransform().Equals(Start));
    auto Matches = [&]()
    {
        FTransform Near = Studio->GetActorTransform();
        FTransform Far = Remote->GetActorTransform();
        Near.RemoveScaling();
        Far.RemoveScaling();
        return Copy->GetActorTransform().GetRelativeTransform(Near).Equals(
            Source->GetActorTransform().GetRelativeTransform(Far), 0.001);
    };
    TestTrue(TEXT("Source translation and rotation match"), Matches());
    const FTransform BeforeScreenMove = Copy->GetActorTransform();
    Remote->AddActorWorldOffset(FVector(22, -35, 0));
    Module.Tick(0.2f);
    TestTrue(TEXT("Screen-only movement waits for alignment"), BeforeScreenMove.Equals(Copy->GetActorTransform()));
    Module.SyncForeground();
    TestTrue(TEXT("Alignment uses the current screen"), Matches());
    TestFalse(TEXT("Screen move changes copy offset"), BeforeScreenMove.Equals(Copy->GetActorTransform()));
    // The binding selector must not change which set a destructive operation affects.
    Module.BindingSlot = 1;
    GEditor->SelectNone(false, true, false);
    Module.RemoveForeground(ERemovalScope::Selected);
    TestEqual(TEXT("No selection keeps the copy"), StudioProps(World, 4).Num(), 1);

    GEditor->SelectActor(Source, true, true);
    Module.RemoveForeground(ERemovalScope::Selected);
    TestEqual(TEXT("Unlink by source removes only the copy"), StudioProps(World, 4).Num(), 0);
    TestTrue(TEXT("Source survives unlink"), IsValid(Source) && Source->GetLevel() == Level);
    TestFalse(TEXT("Unlink restores nDisplay visibility"),
        Remote->GetConfigData()->StageSettings.HideList.AutoAddedActors.Contains(Source));
    TestTrue(TEXT("Unlink can be undone"), GEditor->UndoTransaction());
    Module.Tick(0.2f);
    TestEqual(TEXT("Undo restores the linked copy"), StudioProps(World, 4).Num(), 1);
    TestTrue(TEXT("Undo restores the nDisplay exclusion"),
        Remote->GetConfigData()->StageSettings.HideList.AutoAddedActors.Contains(Source));
    TestTrue(TEXT("Unlink can be redone"), GEditor->RedoTransaction());
    Module.Tick(0.2f);
    TestEqual(TEXT("Redo removes the copy"), StudioProps(World, 4).Num(), 0);

    AStaticMeshActor* Second = World->SpawnActor<AStaticMeshActor>(Spawn);
    Second->GetStaticMeshComponent()->SetStaticMesh(Source->GetStaticMeshComponent()->GetStaticMesh());
    auto LinkBoth = [&]()
    {
        GEditor->SelectNone(false, true, false);
        GEditor->SelectActor(Source, true, false);
        GEditor->SelectActor(Second, true, true);
        Module.LinkSelected();
    };
    LinkBoth();
    const auto Pair = StudioProps(World, 4);
    if (!TestEqual(TEXT("Two linked props"), Pair.Num(), 2)) return false;
    GEditor->SelectNone(false, true, false);
    GEditor->SelectActor(Pair[0], true, true);
    Module.RemoveForeground(ERemovalScope::Selected);
    TestEqual(TEXT("Selecting a studio copy unlinks just that copy"), StudioProps(World, 4).Num(), 1);
    LinkBoth();
    for (AActor* Item : StudioProps(World, 4)) GEditor->SelectActor(Item, true, false);
    Module.RemoveForeground(ERemovalScope::Selected);
    TestEqual(TEXT("Selecting both sides of two links deduplicates the copies"), StudioProps(World, 4).Num(), 0);

    LinkBoth();
    GEditor->SelectNone(false, true, false);
    Spawn.OverrideLevel = World->PersistentLevel;
    AActor* Other = World->SpawnActor<AStaticMeshActor>(Spawn);
    SetTag(*Other, FName(*(LinkPrefix(1) + Source->GetActorGuid().ToString(EGuidFormats::Digits))), true);
    AActor* Legacy = World->SpawnActor<AStaticMeshActor>(Spawn);
    SetTag(*Legacy, FName(*(SlotPosePrefix(4) + FTransform::Identity.ToString())), true);
    const int32 Count = StudioProps(World, 4).Num();
    TestEqual(TEXT("Two copies and a legacy prop"), Count, 3);
    GEditor->SelectActor(Other, true, true);
    Module.RemoveForeground(ERemovalScope::Selected);
    TestTrue(TEXT("A selected copy from another set is ignored"), IsValid(Other) && StudioProps(World, 4).Num() == Count);
    GEditor->SelectNone(false, true, false);
    Module.LinkSelected();
    TestEqual(TEXT("Empty update cannot delete props"), StudioProps(World, 4).Num(), Count);
    bool bAsked = false;
    Module.RemoveForeground(ERemovalScope::CurrentScene, [&](const FText&) { bAsked = true; return false; });
    TestTrue(TEXT("Cancel keeps all props"), bAsked && StudioProps(World, 4).Num() == Count);
    Module.RemoveForeground(ERemovalScope::CurrentScene, [](const FText&) { return true; });
    TestTrue(TEXT("Clear protects old moved originals"), IsValid(Legacy) && StudioProps(World, 4).Num() == 1);
    TestTrue(TEXT("Clear keeps other sets and both originals"), IsValid(Other) && IsValid(Source) && IsValid(Second));
    TestFalse(TEXT("Clear releases both sources"),
        Remote->GetConfigData()->StageSettings.HideList.AutoAddedActors.Contains(Source)
        || Remote->GetConfigData()->StageSettings.HideList.AutoAddedActors.Contains(Second));
    Module.RemoveForeground(ERemovalScope::CurrentScene, [&](const FText&) { AddError(TEXT("No links left to confirm")); return false; });
    TestTrue(TEXT("Undo clear"), GEditor->UndoTransaction());
    Module.Tick(0.2f);
    TestEqual(TEXT("One undo restores all cleared props"), StudioProps(World, 4).Num(), Count);

    // A console already linked before its mesh parts and lamps were attached.
    Spawn.OverrideLevel = Level;
    TArray<AActor*> Tree{Source};
    for (int32 Index = 0; Index < 3; ++Index)
    {
        auto* Part = World->SpawnActor<AStaticMeshActor>(Spawn);
        Part->GetStaticMeshComponent()->SetStaticMesh(Source->GetStaticMeshComponent()->GetStaticMesh());
        Part->SetActorLocation(Source->GetActorLocation() + FVector(30 * Index, 50, 25));
        // A light in the middle of the tree must not prune its mesh descendants.
        if (Index == 1) Part->GetStaticMeshComponent()->SetMobility(EComponentMobility::Movable);
        TestTrue(TEXT("Attach console part"), Part->AttachToActor(Index == 1 ? Tree[2] : Source,
            FAttachmentTransformRules::KeepWorldTransform));
        auto* Lamp = World->SpawnActor<APointLight>(Spawn);
        Lamp->SetActorLocation(Part->GetActorLocation() + FVector(10, 0, 40));
        TestTrue(TEXT("Attach grandchild lamp"), Lamp->AttachToActor(Part, FAttachmentTransformRules::KeepWorldTransform));
        Tree.Add(Part);
        Tree.Add(Lamp);
    }
    UPointLightComponent* Embedded = NewObject<UPointLightComponent>(Tree[1]);
    Tree[1]->AddInstanceComponent(Embedded);
    Embedded->SetupAttachment(Tree[1]->GetRootComponent());
    Embedded->RegisterComponent();
    TestTrue(TEXT("A standalone lamp is ignored"), ForegroundSources({Tree[6]}).IsEmpty());
    GEditor->SelectNone(false, true, false);
    GEditor->SelectActor(Source, true, true);
    const bool bWasGroupingActive = UActorGroupingUtils::IsGroupingActive();
    UActorGroupingUtils::SetGroupingActive(false);
    Module.LinkSelected();
    TestFalse(TEXT("Copy restores disabled editor grouping"), UActorGroupingUtils::IsGroupingActive());
    UActorGroupingUtils::SetGroupingActive(bWasGroupingActive);
    TestEqual(TEXT("Only the three mesh descendants are added"), StudioProps(World, 4).Num(), Count + 3);
    TestTrue(TEXT("Expansion leaves original selection intact"), SelectedActors() == TArray<AActor*>{Source});
    GEditor->SelectActor(Tree[1], true, false);
    GEditor->SelectActor(Tree[2], true, true);
    Module.LinkSelected();
    const auto Linked = StudioProps(World, 4);
    TestEqual(TEXT("Overlapping selections reuse their copies"), Linked.Num(), Count + 3);
    TestEqual(TEXT("Original multi-selection restored"), SelectedActors().Num(), 3);
    Source->AddActorWorldOffset(FVector(63, -41, 7));
    Source->SetActorRotation(FRotator(0, -20, 0));
    Module.Tick(0.2f);
    for (int32 Index = 0; Index < Tree.Num(); ++Index)
    {
        AActor* Item = Tree[Index];
        AActor* const* Found = Linked.FindByPredicate([&](AActor* Candidate)
        {
            return SourceId(*Candidate, 4) == Item->GetActorGuid();
        });
        if (Item->IsA<APointLight>())
        {
            TestNull(TEXT("No foreground copy of a light"), Found);
            TestFalse(TEXT("Original light stays out of the exclusion list"),
                Remote->GetConfigData()->StageSettings.HideList.AutoAddedActors.Contains(Item));
            TestTrue(TEXT("Light attachment preserved"), Item->GetAttachParentActor() == Tree[Index - 1]);
            continue;
        }
        if (!TestNotNull(TEXT("Every mesh has its own link"), Found)) return false;
        TestTrue(TEXT("Retain the original mesh actor type"), (*Found)->GetClass() == Item->GetClass());
        if (Index == 1)
        {
            TestTrue(TEXT("Original built-in lamp remains enabled"), Embedded->bAffectsWorld);
            const auto* CopiedLamp = (*Found)->FindComponentByClass<ULightComponentBase>();
            TestTrue(TEXT("A built-in lamp cannot light the studio"), !CopiedLamp || !CopiedLamp->bAffectsWorld);
        }
        TestTrue(TEXT("Map every descendant into the studio"), (*Found)->GetActorTransform().Equals(
            ToStudio(Item->GetActorTransform(), FTransform::Identity, Remote->GetActorTransform(), Studio->GetActorTransform())));
        TestTrue(TEXT("All linked sources excluded from nDisplay"),
            Remote->GetConfigData()->StageSettings.HideList.AutoAddedActors.Contains(Item));
        if (Index > 0)
        {
            TestTrue(TEXT("Original attachments preserved"),
                Item->GetAttachParentActor() == (Index == 3 ? Tree[2] : Source));
        }
    }
    Panel->RequestCloseTab();
    return true;
}
#endif

#undef LOCTEXT_NAMESPACE

