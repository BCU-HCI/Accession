// Copyright (C) HCI-BCU 2025. All rights reserved.

#include "Viewport/ViewportTargetIndexer.h"
#include "Viewport/AccessionViewportSettings.h"
#include "AccessionLogging.h"

#include "EditorViewportClient.h"
#include "EngineUtils.h"
#include "SceneView.h"
#include "Components/PrimitiveComponent.h"
#include "GameFramework/Actor.h"
#include "GameFramework/WorldSettings.h"
#include "Engine/Level.h"
#include "Engine/World.h"
#include "CollisionQueryParams.h"
#include "Components/ShapeComponent.h"
#include "GameFramework/Volume.h"

// FViewportTarget

bool FViewportTarget::IsValid() const
{
	if (bChunk)
	{
		return Members.ContainsByPredicate([](const TWeakObjectPtr<AActor>& Member)
			{ return Member.IsValid(); });
	}

	return Component.IsValid() || Actor.IsValid();
}

FBox FViewportTarget::GetBounds() const
{
	if (bChunk)
	{
		return ChunkBounds;
	}

	if (const UPrimitiveComponent* Comp = Component.Get())
	{
		return Comp->Bounds.GetBox();
	}

	if (const AActor* OwnerActor = Actor.Get())
	{
		const FBox Box = OwnerActor->GetComponentsBoundingBox(/*bNonColliding*/ true, /*bIncludeFromChildActors*/ true);
		if (Box.IsValid)
		{
			return Box;
		}

		// Actors without primitive bounds (e.g. some lights, empty actors) still get a small box at their pivot.
		return FBox::BuildAABB(OwnerActor->GetActorLocation(), FVector(50.0));
	}

	return FBox(ForceInit);
}

FString FViewportTarget::GetLabel() const
{
	if (bChunk)
	{
		return FString::Printf(TEXT("Chunk (%d, %d, %d), %d Items"), Cell.X, Cell.Y, Cell.Z, Members.Num());
	}

	if (const UPrimitiveComponent* Comp = Component.Get())
	{
		return Comp->GetName();
	}

	if (const AActor* OwnerActor = Actor.Get())
	{
		return OwnerActor->GetActorLabel();
	}

	return TEXT("<Invalid>");
}

FViewportTargetKey FViewportTarget::GetKey() const
{
	FViewportTargetKey Key;
	if (bChunk)
	{
		Key.bChunk = true;
		Key.Cell = Cell;
	}
	else
	{
		Key.Object = Component.IsValid() ? FObjectKey(Component.Get()) : FObjectKey(Actor.Get());
	}
	return Key;
}

// Helpers

namespace ViewportIndexerUtils
{
	/** Projects a world point to viewport pixels. Returns false when the point is behind the camera. */
	static bool ProjectToPixel(const FSceneView& View, const FVector& WorldPoint, FVector2D& OutPixel)
	{
		const FVector4 ScreenPoint = View.WorldToScreen(WorldPoint);
		if (ScreenPoint.W <= UE_KINDA_SMALL_NUMBER)
		{
			return false;
		}

		return View.ScreenToPixel(ScreenPoint, OutPixel);
	}

	/** True if a trace from the camera to the sample point reaches the target before anything else. */
	static bool IsSampleVisible(UWorld* World, const FVector& From, const FVector& To, const FViewportTarget& Target)
	{
		FCollisionQueryParams Params(SCENE_QUERY_STAT(AccessionViewportOcclusion), /*bTraceComplex*/ true);

		FHitResult Hit;
		if (!World->LineTraceSingleByChannel(Hit, From, To, ECC_Visibility, Params))
		{
			// Nothing in the way (or the target has no collision).
			return true;
		}

		const AActor* HitActor = Hit.GetActor();
		if (Target.Component.IsValid())
		{
			return Hit.GetComponent() == Target.Component.Get() || HitActor == Target.Component->GetOwner();
		}

		return HitActor == Target.Actor.Get();
	}
}

// FViewportTargetIndexer

void FViewportTargetIndexer::Refresh(FEditorViewportClient* Client, bool bFull)
{
	// Only deleted items give their number back. Leaving the view never does.
	PruneDestroyed();

	TArray<FCandidate> Candidates;
	GatherCandidates(Client, Candidates);

	// Largest items get the label slots (and, when new, the smallest free numbers).
	Candidates.Sort([](const FCandidate& A, const FCandidate& B)
		{ return A.ScreenCoverage > B.ScreenCoverage; });

	const int32 MaxLabels = GetDefault<UAccessionViewportSettings>()->MaxLabels;

	TArray<int32> NewVisible;

	// Idle refresh (camera still): keep what is already labelled, so items right on the edge of a threshold
	// (screen size, occlusion, the label limit) don't drop out and come back on alternate refreshes.
	if (!bFull)
	{
		for (const int32 Index : VisibleIndexes)
		{
			const FViewportTarget* Target = IndexToTarget.Find(Index);
			if (!Target || !Target->IsValid())
				continue;

			// Items hidden or removed from the level since the last refresh do go.
			if (!Target->IsChunk() && !Target->Component.IsValid() && !IsIndexableActor(Target->Actor.Get()))
				continue;

			NewVisible.Add(Index);
		}
	}

	for (const FCandidate& Candidate : Candidates)
	{
		const FViewportTargetKey Key = Candidate.Target.GetKey();

		int32 Index;
		if (const int32* Existing = TargetToIndex.Find(Key))
		{
			Index = *Existing;

			// Keep the stored target current: a chunk's items and bounds change as items move in and out of view.
			IndexToTarget[Index] = Candidate.Target;

			if (NewVisible.Contains(Index))
				continue;
		}
		else
		{
			if (NewVisible.Num() >= MaxLabels)
				continue;

			Index = TakeIndex();
			IndexToTarget.Add(Index, Candidate.Target);
			TargetToIndex.Add(Key, Index);

			UE_LOG(LogAccession, Log, TEXT("ViewportTargetIndexer: %d -> %s"), Index, *Candidate.Target.GetLabel());
		}

		if (NewVisible.Num() >= MaxLabels)
			continue;

		NewVisible.Add(Index);
	}

	NewVisible.Sort();

	if (NewVisible != VisibleIndexes)
	{
		UE_LOG(LogAccession, Verbose, TEXT("ViewportTargetIndexer: Visible Set Changed (%s Refresh, %d -> %d Labels)."),
			bFull ? TEXT("Full") : TEXT("Idle"), VisibleIndexes.Num(), NewVisible.Num());
	}

	VisibleIndexes = MoveTemp(NewVisible);
}

void FViewportTargetIndexer::PruneDestroyed()
{
	TSet<int32> Released;
	for (auto It = IndexToTarget.CreateIterator(); It; ++It)
	{
		if (!It.Value().IsValid())
		{
			UE_LOG(LogAccession, Log, TEXT("ViewportTargetIndexer: %d Released (Item Deleted)."), It.Key());

			Released.Add(It.Key());
			FreedIndexes.HeapPush(It.Key());
			It.RemoveCurrent();
		}
	}

	if (Released.IsEmpty())
		return;

	// The target is gone, so its key can't be rebuilt from it: remove the reverse entry by index instead.
	for (auto It = TargetToIndex.CreateIterator(); It; ++It)
	{
		if (Released.Contains(It.Value()))
		{
			It.RemoveCurrent();
		}
	}

	VisibleIndexes.RemoveAll([&Released](int32 Index)
		{ return Released.Contains(Index); });
}

void FViewportTargetIndexer::Reset()
{
	IndexToTarget.Reset();
	TargetToIndex.Reset();
	VisibleIndexes.Reset();
	FreedIndexes.Reset();
	NextIndex = FirstIndex;
	OpenChunk.Reset();
}

FString FViewportTargetIndexer::Describe() const
{
	FString Out;
	for (const int32 Index : GetSortedIndexes())
	{
		const FViewportTarget& Target = IndexToTarget[Index];
		Out += FString::Printf(TEXT("  %3d %s %s\n"),
			Index,
			VisibleIndexes.Contains(Index) ? TEXT("[visible]") : TEXT("         "),
			*Target.GetLabel());
	}
	return Out;
}

const FViewportTarget* FViewportTargetIndexer::Find(int32 Index) const
{
	const FViewportTarget* Found = IndexToTarget.Find(Index);
	return (Found && Found->IsValid()) ? Found : nullptr;
}

int32 FViewportTargetIndexer::FindIndex(const FViewportTargetKey& TargetKey) const
{
	const int32* Found = TargetToIndex.Find(TargetKey);
	return Found ? *Found : INDEX_NONE;
}

TArray<int32> FViewportTargetIndexer::GetSortedIndexes() const
{
	TArray<int32> Indexes;
	IndexToTarget.GetKeys(Indexes);
	Indexes.Sort();
	return Indexes;
}

FIntVector FViewportTargetIndexer::GetCell(const FVector& Point, double ChunkSize)
{
	return FIntVector(
		FMath::FloorToInt(Point.X / ChunkSize),
		FMath::FloorToInt(Point.Y / ChunkSize),
		FMath::FloorToInt(Point.Z / ChunkSize));
}

FBox FViewportTargetIndexer::GetCellBox(const FIntVector& Cell, double ChunkSize)
{
	const FVector Min = FVector(Cell) * ChunkSize;
	return FBox(Min, Min + FVector(ChunkSize));
}

int32 FViewportTargetIndexer::TakeIndex()
{
	if (!FreedIndexes.IsEmpty())
	{
		int32 Index;
		FreedIndexes.HeapPop(Index);
		return Index;
	}

	return NextIndex++;
}

void FViewportTargetIndexer::GatherCandidates(FEditorViewportClient* Client, TArray<FCandidate>& OutCandidates) const
{
	UWorld* World = Client ? Client->GetWorld() : nullptr;
	if (!World || !Client->Viewport || Client->Viewport->GetSizeXY().GetMin() <= 0)
	{
		return;
	}

	const UAccessionViewportSettings* Settings = GetDefault<UAccessionViewportSettings>();

	// Build a scene view matching what the user currently sees, for frustum tests and projection.
	FSceneViewFamilyContext ViewFamily(
		FSceneViewFamily::ConstructionValues(Client->Viewport, Client->GetScene(), Client->EngineShowFlags)
		.SetRealtimeUpdate(Client->IsRealtime()));

	const FSceneView* View = Client->CalcSceneView(&ViewFamily);
	if (!View)
	{
		return;
	}

	const FIntRect ViewRect = View->UnscaledViewRect;
	const double ViewArea = FMath::Max<double>(1.0, double(ViewRect.Width()) * double(ViewRect.Height()));
	const FVector ViewOrigin = View->ViewMatrices.GetViewOrigin();

	// Usable bounds: valid, not huge (sky spheres, landscapes, volumes), and at least partly in the view frustum.
	auto IsInFrustum = [&](const FBox& Bounds) -> bool
		{
			return Bounds.IsValid &&
				Bounds.GetExtent().GetMax() <= Settings->MaxTargetExtent &&
				View->ViewFrustum.IntersectBox(Bounds.GetCenter(), Bounds.GetExtent());
		};

	// Fraction of the viewport the bounds cover, or -1 when their centre (where the label sits) is off screen.
	auto GetScreenCoverage = [&](const FBox& Bounds) -> float
		{
			FVector Centre, Extent;
			Bounds.GetCenterAndExtents(Centre, Extent);

			FVector2D CentrePixel;
			if (!ViewportIndexerUtils::ProjectToPixel(*View, Centre, CentrePixel) ||
				!FBox2D(FVector2D(ViewRect.Min), FVector2D(ViewRect.Max)).IsInside(CentrePixel))
				return -1.f;

			// Approximate on-screen size from the projected bounds corners.
			FBox2D ScreenBox(ForceInit);
			for (int32 Corner = 0; Corner < 8; ++Corner)
			{
				const FVector CornerPoint = Centre + Extent * FVector(
					(Corner & 1) ? 1.0 : -1.0,
					(Corner & 2) ? 1.0 : -1.0,
					(Corner & 4) ? 1.0 : -1.0);

				FVector2D CornerPixel;
				if (ViewportIndexerUtils::ProjectToPixel(*View, CornerPoint, CornerPixel))
				{
					ScreenBox += CornerPixel;
				}
			}

			if (!ScreenBox.bIsValid)
				return -1.f;

			ScreenBox.Min = ScreenBox.Min.ComponentMax(FVector2D(ViewRect.Min));
			ScreenBox.Max = ScreenBox.Max.ComponentMin(FVector2D(ViewRect.Max));

			const FVector2D ScreenSize = (ScreenBox.Max - ScreenBox.Min).ComponentMax(FVector2D::ZeroVector);
			return float((ScreenSize.X * ScreenSize.Y) / ViewArea);
		};

	// Adds a single item if it is big enough on screen and not hidden behind other geometry.
	auto ConsiderItem = [&](const FViewportTarget& Target)
		{
			const FBox Bounds = Target.GetBounds();
			if (!IsInFrustum(Bounds))
				return;

			const float Coverage = GetScreenCoverage(Bounds);
			if (Coverage < Settings->MinScreenCoverage)
				return;

			if (Settings->bOcclusionTest && !Client->IsOrtho())
			{
				const FVector Centre = Bounds.GetCenter();
				const FVector TopCentre = Centre + FVector(0.0, 0.0, Bounds.GetExtent().Z * 0.9);

				if (!ViewportIndexerUtils::IsSampleVisible(World, ViewOrigin, Centre, Target) &&
					!ViewportIndexerUtils::IsSampleVisible(World, ViewOrigin, TopCentre, Target))
					return;
			}

			FCandidate& Candidate = OutCandidates.AddDefaulted_GetRef();
			Candidate.Target = Target;
			Candidate.ScreenCoverage = Coverage;
		};

	// Asset editors usually show a single preview actor, so its components are the useful targets.
	if (World->WorldType == EWorldType::EditorPreview)
	{
		for (TActorIterator<AActor> It(World); It; ++It)
		{
			AActor* Actor = *It;
			if (!::IsValid(Actor) || Actor->IsA<AWorldSettings>())
				continue;

			Actor->ForEachComponent<UPrimitiveComponent>(false, [&](UPrimitiveComponent* Component)
				{
					if (!Component->IsRegistered() || !Component->IsVisible() || Component->IsVisualizationComponent())
						return;

					FViewportTarget Target;
					Target.Actor = Actor;
					Target.Component = Component;
					ConsiderItem(Target); });
		}
		return;
	}

	if (Settings->NavigationMode != EAccessionNavigationMode::Chunked)
	{
		for (TActorIterator<AActor> It(World); It; ++It)
		{
			if (IsIndexableActor(*It))
			{
				FViewportTarget Target;
				Target.Actor = *It;
				ConsiderItem(Target);
			}
		}
		return;
	}

	// Chunked: group items by the grid cell their centre is in.
	const double ChunkSize = FMath::Max<double>(Settings->ChunkSize, 100.0);
	const double ExpandDistance = ChunkSize * Settings->ChunkExpandDistance;

	TMap<FIntVector, TArray<FViewportTarget>> Cells;
	for (TActorIterator<AActor> It(World); It; ++It)
	{
		if (!IsIndexableActor(*It))
			continue;

		FViewportTarget Target;
		Target.Actor = *It;

		const FBox Bounds = Target.GetBounds();
		if (IsInFrustum(Bounds))
		{
			Cells.FindOrAdd(GetCell(Bounds.GetCenter(), ChunkSize)).Add(Target);
		}
	}

	for (const TPair<FIntVector, TArray<FViewportTarget>>& Pair : Cells)
	{
		const FIntVector& Cell = Pair.Key;
		const TArray<FViewportTarget>& Items = Pair.Value;
		const FBox CellBox = GetCellBox(Cell, ChunkSize);

		// Near chunks, the opened chunk, and chunks with too few items to be worth grouping show their items.
		const bool bNear = CellBox.ComputeSquaredDistanceToPoint(ViewOrigin) <= FMath::Square(ExpandDistance);
		const bool bOpen = OpenChunk.IsSet() && OpenChunk.GetValue() == Cell;

		if (bNear || bOpen || Items.Num() < Settings->ChunkMinItems)
		{
			for (const FViewportTarget& Item : Items)
			{
				ConsiderItem(Item);
			}
			continue;
		}

		// Far: one chunk target stands in for its items. Its bounds are the items' bounds clipped to the cell,
		// so a large floor overlapping several cells doesn't stretch it.
		FViewportTarget Chunk;
		Chunk.bChunk = true;
		Chunk.Cell = Cell;

		for (const FViewportTarget& Item : Items)
		{
			Chunk.Members.Add(Item.Actor);

			const FBox Clipped = Item.GetBounds().Overlap(CellBox);
			Chunk.ChunkBounds += Clipped.IsValid ? Clipped : Item.GetBounds();
		}

		// No occlusion test: a group is worth showing while any of it may be in view.
		const float Coverage = GetScreenCoverage(Chunk.ChunkBounds);
		if (Coverage < Settings->MinScreenCoverage)
			continue;

		FCandidate& Candidate = OutCandidates.AddDefaulted_GetRef();
		Candidate.Target = MoveTemp(Chunk);
		Candidate.ScreenCoverage = Coverage;
	}
}

bool FViewportTargetIndexer::IsIndexableActor(const AActor* Actor)
{
	if (!::IsValid(Actor) || Actor->IsA<AWorldSettings>())
		return false;

	if (Actor->IsHiddenEd() || !Actor->IsListedInSceneOutliner())
		return false;

	if (const ULevel* Level = Actor->GetLevel(); Level && !Level->bIsVisible)
		return false;

	return true;
}

bool FViewportTargetIndexer::IsVisibleGeometry(const UPrimitiveComponent* Component)
{
	if (!Component || !Component->IsRegistered() || !Component->IsVisible())
		return false;

	// Editor sprites and arrows (lights, Player Start, cameras), and collision / trigger shapes.
	return !Component->IsEditorOnly() && !Component->IsVisualizationComponent() && !Component->IsA<UShapeComponent>();
}

FBox FViewportTargetIndexer::GetVisibleGeometryBounds(const AActor* Actor)
{
	FBox Bounds(ForceInit);

	// Volumes (post process, nav mesh bounds, triggers...) only draw as editor wireframes.
	if (!::IsValid(Actor) || Actor->IsA<AVolume>())
		return Bounds;

	Actor->ForEachComponent<UPrimitiveComponent>(/*bIncludeFromChildActors*/ true, [&Bounds](const UPrimitiveComponent* Component)
		{
			if (IsVisibleGeometry(Component))
				Bounds += Component->Bounds.GetBox(); });

	return Bounds;
}