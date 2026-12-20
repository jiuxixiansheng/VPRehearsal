#include "VPPlaneNavigation.h"

#include "Components/StaticMeshComponent.h"
#include "Engine/Level.h"
#include "Engine/World.h"
#include "NavigationSystem.h"
#include "NavMesh/NavMeshBoundsVolume.h"
#include "NavMesh/RecastNavMesh.h"

namespace VPForeground
{
namespace
{
UStaticMeshComponent* FindTeleportFloor(UWorld* World)
{
    static const FName Map(TEXT("/Game/VprodProject/Maps/Preview/YuYan_Total"));
    static const FName Content(TEXT("/Game/Developers/SZA/VPStage/LED/YY_LED_Content"));
    // Same component tag as BP_YY_RehearsalPawn.ResolveYYTeleportPlane.
    static const FName TeleportSurface(TEXT("YYTeleportSurface"));
    if (!IsValid(World) || World->WorldType != EWorldType::Editor || World->bIsTearingDown
        || World->GetOutermost()->GetFName() != Map)
    {
        return nullptr;
    }
    for (ULevel* Level : World->GetLevels())
    {
        if (!IsValid(Level) || !Level->bIsVisible || Level->GetOutermost()->GetFName() != Content)
            continue;
        for (AActor* Actor : Level->Actors)
        {
            if (!IsValid(Actor) || !Actor->IsA<ANavMeshBoundsVolume>())
                continue;
            for (UActorComponent* Component : Actor->GetComponents())
            {
                auto* Plane = Cast<UStaticMeshComponent>(Component);
                if (IsValid(Plane) && Plane->IsRegistered() && Plane->ComponentHasTag(TeleportSurface)
                    && Plane->GetStaticMesh() && Plane->CanEverAffectNavigation())
                    return Plane;
            }
        }
    }
    return nullptr;
}
}

void FPlaneNavigation::RestoreOutside(const FBox& Region)
{
    UNavigationSystemV1* Nav = System.Get();
    if (!Nav || IsEngineExitRequested() || !Nav->GetWorld() || Nav->GetWorld()->bIsTearingDown)
    {
        Excluded.Reset();
        return;
    }
    for (auto It = Excluded.CreateIterator(); It; ++It)
    {
        UObject* Object = It.Key().Get();
        if (Object && Region.IsValid && Region.Intersect(It.Value()))
            continue;
        It.RemoveCurrent();
        if (!Object || Object->GetWorld() != Nav->GetWorld())
            continue;
        const FNavigationElementHandle Handle(Object);
        if (Nav->GetNavOctreeIdForElement(Handle) || Nav->HasPendingUpdateForElement(Handle))
            continue;
        if (auto* Component = Cast<UActorComponent>(Object))
        {
            if (Component->IsRegistered())
                UNavigationSystemV1::OnComponentRegistered(Component);
        }
        else if (auto* Actor = Cast<AActor>(Object); Actor && Actor->GetLevel() && Actor->GetLevel()->bIsVisible)
        {
            UNavigationSystemV1::OnNavRelevantObjectRegistered(*Actor);
        }
    }
}

void FPlaneNavigation::Reset()
{
    RestoreOutside(FBox(ForceInit));
    System.Reset();
    Floor.Reset();
    LastBounds.Init();
    Query.Init();
}

void FPlaneNavigation::Update(UWorld* World)
{
    UStaticMeshComponent* Plane = FindTeleportFloor(World);
    UNavigationSystemV1* Nav = Plane ? UNavigationSystemV1::GetCurrent(World) : nullptr;
    if (Nav && (Nav->IsNavigationOctreeLocked() || Nav->IsNavigationUpdateLocked()))
        return;
    if (!Nav || !Nav->GetNavOctree() || Plane != Floor.Get() || Nav != System.Get())
    {
        Reset();
        if (!Nav || !Nav->GetNavOctree())
            return;
        System = Nav;
        Floor = Plane;
    }

    auto* Volume = CastChecked<ANavMeshBoundsVolume>(Plane->GetOwner());
    const FBox Bounds = Volume->GetComponentsBoundingBox(true);
    const FTransform& Pose = Plane->GetComponentTransform();
    const bool bMoved = !LastBounds.IsValid || !Bounds.Equals(LastBounds, 0.01) || !Pose.Equals(LastTransform);
    if (bMoved)
    {
        // Attachment moves do not always emit a direct volume edit. Invalidate
        // both footprints, including the old tiles when the new pose is far away.
        Nav->OnNavigationBoundsUpdated(Volume);
        UNavigationSystemV1::UpdateComponentInNavOctree(*Plane);
        if (LastBounds.IsValid)
            Nav->AddDirtyArea(LastBounds, ENavigationDirtyFlag::All);
        Nav->AddDirtyArea(Bounds, ENavigationDirtyFlag::All);
        LastBounds = Bounds;
        LastTransform = Pose;
        // Recast gathers the whole touching tiles plus their rasterization border.
        const auto* Recast = Cast<ARecastNavMesh>(Nav->GetDefaultNavDataInstance());
        const double Tile = Recast ? Recast->GetTileSizeUU() : 1024.0;
        Query = Bounds.ExpandBy(FVector(Tile + 200.0, Tile + 200.0, 200.0));
    }
    if (bMoved || World->GetLevels().Num() != LastLevelCount)
    {
        LastLevelCount = World->GetLevels().Num();
        RestoreOutside(Query);
    }

    // This spatial query stays cheap while idle: excluded sources have already
    // left the tree. Stream-in, undo, re-registration and a full rebuild can
    // insert them again. Never mutate the octree from inside its iterator.
    TArray<TPair<UObject*, FBox>> Pending;
    Nav->GetNavOctree()->FindElementsWithBoundsTest(FBoxCenterAndExtent(Query),
        [&](const FNavigationOctreeElement& Element)
        {
            const auto& Source = Element.GetSourceElement();
            UObject* Object = const_cast<UObject*>(Source->GetWeakUObject().Get());
            if (!Object || Object == Plane || (!Object->IsA<UActorComponent>() && !Object->IsA<AActor>())
                || Source->GetHandle() != FNavigationElementHandle(Object))
                return;
            const FBox Box = Element.Bounds.GetBox();
            // Never unregister a shared object also supplying studio navigation.
            for (const FNavigationBounds& Other : Nav->GetNavigationBounds())
            {
                if (Other.Level.Get() == World->PersistentLevel && Other.AreaBox.Intersect(Box))
                    return;
            }
            Pending.Emplace(Object, Box);
        });
    for (const auto& Item : Pending)
    {
        UNavigationSystemV1::OnNavRelevantObjectUnregistered(*Item.Key);
        Excluded.Add(Item.Key, Item.Value);
    }
}

void FPlaneNavigation::Report(UWorld* World) const
{
    auto* Nav = System.Get();
    if (!Nav || Nav->GetWorld() != World || !Floor.IsValid() || !Query.IsValid || !Nav->GetNavOctree())
    {
        UE_LOG(LogTemp, Display, TEXT("VP.NavCheck inactive (requires YuYan_Total and YY_LED_Content)."));
        return;
    }
    int32 FloorCount = 0, OtherCount = 0;
    Nav->GetNavOctree()->FindElementsWithBoundsTest(FBoxCenterAndExtent(Query),
        [&](const FNavigationOctreeElement& Element)
        {
            const UObject* Source = Element.GetSourceElement()->GetWeakUObject().Get();
            if (Source == Floor.Get())
                ++FloorCount;
            else if (++OtherCount <= 5)
                UE_LOG(LogTemp, Display, TEXT("VP.NavCheck extra source: %s"), *GetPathNameSafe(Source));
        });
    UE_LOG(LogTemp, Display, TEXT("VP.NavCheck Plane=%d Other=%d Excluded=%d Bounds=%s"),
        FloorCount, OtherCount, Excluded.Num(), *LastBounds.ToString());
}
}
