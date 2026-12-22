#include "VPSequenceOrigins.h"

#include "DefaultLevelSequenceInstanceData.h"
#include "Editor.h"
#include "Engine/LevelStreaming.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "LevelSequenceActor.h"
#include "UObject/ObjectSaveContext.h"
#include "VPSceneCatalog.h"
#include "VPSceneSwitch.h"

namespace VPForeground
{
namespace
{
using FLevelOrigins = TMap<ULevel*, FTransform>;

FLevelOrigins FindOrigins(UWorld* World)
{
    FLevelOrigins Origins;
    if (!IsValid(World) || !World->PersistentLevel || World->GetStreamingLevels().IsEmpty()) return Origins;

    const TArray<int32> Slots = SceneSlots(World);
    TSet<FName> Registered;
    for (int32 Slot : Slots)
    {
        const FName Name = BoundPackage(World, Slot);
        if (!Name.IsNone()) Registered.Add(Name);
    }
    for (ULevelStreaming* Stream : World->GetStreamingLevels())
    {
        ULevel* Level = IsValid(Stream) ? Stream->GetLoadedLevel() : nullptr;
        if (!IsValid(Level) || Level == World->PersistentLevel) continue;
        const FString Package = UWorld::RemovePIEPrefix(Stream->GetWorldAssetPackageName());
        const FString ShortName = FPackageName::GetShortName(Package);
        if (ShortName == TEXT("YY_LED_Content") || ShortName == TEXT("YY_LED_Rig")) continue;
        if (!Registered.Contains(FName(*Package)) && !Slots.Contains(NestedOwner(Stream))) continue;

        // Nested streaming entries already include their parent's transform.
        // UE's transform-origin system offsets absolute root positions and rotations only.
        FTransform Origin = Stream->LevelTransform;
        Origin.RemoveScaling();
        if (Origin.IsValid() && !Origin.Equals(FTransform::Identity)) Origins.Add(Level, Origin);
    }
    return Origins;
}

UDefaultLevelSequenceInstanceData* DefaultData(ALevelSequenceActor* Actor)
{
    if (!IsValid(Actor) || Actor->bOverrideInstanceData) return nullptr;
    auto* Data = Cast<UDefaultLevelSequenceInstanceData>(Actor->DefaultInstanceData);
    return IsValid(Data) && Data->GetClass() == UDefaultLevelSequenceInstanceData::StaticClass()
        && !Data->TransformOriginActor ? Data : nullptr;
}
}

void FSequenceOrigins::Start()
{
    FEditorDelegates::PreSaveWorldWithContext.AddRaw(this, &FSequenceOrigins::BeforeSave);
    FWorldDelegates::OnWorldInitializedActors.AddRaw(this, &FSequenceOrigins::OnActorsInitialized);
    FWorldDelegates::LevelAddedToWorld.AddRaw(this, &FSequenceOrigins::OnLevelAdded);
}

void FSequenceOrigins::Stop()
{
    FEditorDelegates::PreSaveWorldWithContext.RemoveAll(this);
    FWorldDelegates::OnWorldInitializedActors.RemoveAll(this);
    FWorldDelegates::LevelAddedToWorld.RemoveAll(this);
    UpdateEditor(nullptr);
}

void FSequenceOrigins::BeforeSave(UWorld*, FObjectPreSaveContext)
{
    // Undo the in-memory editor overlay before serialization, including autosaves.
    // The normal editor tick reapplies it after saving, including after a cancelled save.
    UpdateEditor(nullptr);
}

void FSequenceOrigins::UpdateEditor(UWorld* World)
{
    const FLevelOrigins Origins = FindOrigins(World);
    for (auto It = Overrides.CreateIterator(); It; ++It)
    {
        ALevelSequenceActor* Actor = It.Key().Get();
        FOverride& State = It.Value();
        auto* Data = State.Data.Get();
        if (!Actor || !Data || Actor->DefaultInstanceData != Data ||
            !Data->TransformOrigin.Equals(State.Applied) || Data->TransformOriginActor)
        {
            // A replaced instance or an artist-specified origin belongs to the author.
            It.RemoveCurrent();
            continue;
        }
        const FTransform* Origin = Origins.Find(Actor->GetLevel());
        if (!Origin || !Actor->bOverrideInstanceData)
        {
            Data->TransformOrigin = State.Original;
            Actor->bOverrideInstanceData = false;
            It.RemoveCurrent();
        }
        else if (!Origin->Equals(State.Applied))
        {
            Data->TransformOrigin = State.Applied = *Origin;
        }
    }
    if (Origins.IsEmpty()) return;
    for (TActorIterator<ALevelSequenceActor> It(World); It; ++It)
    {
        ALevelSequenceActor* Actor = *It;
        const FTransform* Origin = Origins.Find(Actor->GetLevel());
        if (!Origin) continue;
        if (auto* Data = DefaultData(Actor))
        {
            Overrides.Add(Actor, FOverride{Data, Data->TransformOrigin, *Origin});
            Data->TransformOrigin = *Origin;
            Actor->bOverrideInstanceData = true;
        }
    }
}

void FSequenceOrigins::OnLevelAdded(ULevel* Level, UWorld* World)
{
    if (World && World->WorldType == EWorldType::Editor && !UE::IsSavingPackage() && !IsGarbageCollecting())
    {
        UpdateEditor(World);
    }
    else if (Level && World && World->IsGameWorld())
    {
        ApplyToPlayWorld(World, Level);
    }
}

void FSequenceOrigins::OnActorsInitialized(const FActorsInitializedParams& Params)
{
    if (Params.World && Params.World->IsGameWorld()) ApplyToPlayWorld(Params.World, nullptr);
}

void FSequenceOrigins::ApplyToPlayWorld(UWorld* World, ULevel* OnlyLevel)
{
    // Runs before BeginPlay's AutoPlay. PIE may already have copied the editor
    // override. DefaultData skips it, as well as any deliberately authored origin.
    for (const auto& Pair : FindOrigins(World))
    {
        if (OnlyLevel && OnlyLevel != Pair.Key) continue;
        for (AActor* Item : Pair.Key->Actors)
        {
            auto* Actor = Cast<ALevelSequenceActor>(Item);
            if (auto* Data = DefaultData(Actor))
            {
                Data->TransformOrigin = Pair.Value;
                Actor->bOverrideInstanceData = true;
            }
        }
    }
}
}
