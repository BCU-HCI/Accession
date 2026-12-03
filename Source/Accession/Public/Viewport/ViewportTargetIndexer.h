// Copyright (C) HCI-BCU 2025. All rights reserved.

#pragma once

#include "CoreMinimal.h"
#include "UObject/ObjectKey.h"

class FEditorViewportClient;
class AActor;
class UPrimitiveComponent;

/** Identifies a target for numbering: an object (actor or component), or a chunk by its grid cell. */
struct ACCESSION_API FViewportTargetKey
{
	FObjectKey Object;
	FIntVector Cell = FIntVector::ZeroValue;
	bool bChunk = false;

	bool operator==(const FViewportTargetKey& Other) const
	{
		return bChunk == Other.bChunk && (bChunk ? Cell == Other.Cell : Object == Other.Object);
	}

	friend uint32 GetTypeHash(const FViewportTargetKey& Key)
	{
		return Key.bChunk ? HashCombine(GetTypeHash(Key.Cell), 0x9e3779b9u) : GetTypeHash(Key.Object);
	}
};

/**
 * Something in a viewport that can be indexed and focused.
 * Level viewports index actors; asset editor (preview) viewports index primitive components.
 * In Chunked navigation, a chunk (an axis aligned grid cell of the scene) can stand in for the items inside it.
 */
struct ACCESSION_API FViewportTarget
{
	TWeakObjectPtr<AActor> Actor;
	TWeakObjectPtr<UPrimitiveComponent> Component;

	/** True for a chunk target, which uses Cell, ChunkBounds and Members instead of Actor / Component. */
	bool bChunk = false;

	/** Grid cell of a chunk target. */
	FIntVector Cell = FIntVector::ZeroValue;

	/** The items in a chunk target, as of the last refresh. */
	TArray<TWeakObjectPtr<AActor>> Members;

	/** Bounds of a chunk target: its items' bounds, clipped to the cell. */
	FBox ChunkBounds = FBox(ForceInit);

	bool IsChunk() const { return bChunk; }

	/** For a chunk, true while any of its items still exists. */
	bool IsValid() const;

	/** World space bounds of the target. Invalid box if the target has gone. */
	FBox GetBounds() const;

	/** Display name, for logging and future spoken / on screen feedback. */
	FString GetLabel() const;

	FViewportTargetKey GetKey() const;
};

/**
 * Gives each item in a world a number that it keeps for the editor session, like the graph indexer does for nodes.
 *
 *  - An item is numbered the first time it is seen, and keeps that number when it leaves the view and comes back.
 *  - Only deleting the item releases its number; the smallest free number is reused for the next new item.
 *  - Refresh() only changes which numbers are visible (labelled) right now, never which item a number points to.
 *
 * One indexer is shared by every viewport showing the same world, so all panes agree on the numbers.
 */
class ACCESSION_API FViewportTargetIndexer
{
public:
	/**
	 * Updates which items are visible in the provided viewport, numbering any seen for the first time.
	 * @param Client A valid viewport client (validated by the caller).
	 * @param bFull True after the camera moved (or the open chunk changed): work out the visible set from scratch.
	 *              False for idle refreshes: keep every label already shown (unless its item was deleted or hidden)
	 *              and only add new items, so borderline items don't flicker on and off.
	 */
	void Refresh(FEditorViewportClient* Client, bool bFull = true);

	/** Forgets every number, so numbering starts again from 0. */
	void Reset();

	/** @return The target for the index (visible or not), or nullptr if the index is unused or the target has gone. */
	const FViewportTarget* Find(int32 Index) const;

	/** @return The index of the target, or INDEX_NONE. */
	int32 FindIndex(const FViewportTargetKey& TargetKey) const;

	/** @return All indexes in ascending order, including items not currently in view. */
	TArray<int32> GetSortedIndexes() const;

	/** @return Indexes visible (and labelled) in the last refreshed viewport, in ascending order. */
	const TArray<int32>& GetVisibleIndexes() const { return VisibleIndexes; }

	/** @return A readable table of every index, for logging. */
	FString Describe() const;

	const TMap<int32, FViewportTarget>& GetEntries() const { return IndexToTarget; }

	int32 Num() const { return IndexToTarget.Num(); }

public:
	/** First index handed out. Matches the graph indexer, which counts from 0. */
	static constexpr int32 FirstIndex = 0;

	/**
	 * Chunked navigation: the chunk last focused. Its items are numbered individually whatever the camera distance,
	 * until another chunk is opened or this is cleared.
	 */
	void SetOpenChunk(TOptional<FIntVector> Cell) { OpenChunk = Cell; }
	TOptional<FIntVector> GetOpenChunk() const { return OpenChunk; }

	/** True for level actors that can be numbered: valid, shown in the editor and the Outliner, in a visible level, not World Settings. */
	static bool IsIndexableActor(const AActor* Actor);

	/** True for a component that renders in the level: registered and visible, not an editor sprite / arrow or a collision / trigger shape. */
	static bool IsVisibleGeometry(const UPrimitiveComponent* Component);

	/** Bounds of what the actor renders in the level (its visible geometry, see IsVisibleGeometry). Invalid box if it renders nothing, or is a volume. */
	static FBox GetVisibleGeometryBounds(const AActor* Actor);

	/** @return The grid cell containing Point, for chunks of the given size. */
	static FIntVector GetCell(const FVector& Point, double ChunkSize);

	/** @return The axis aligned box covered by a grid cell. */
	static FBox GetCellBox(const FIntVector& Cell, double ChunkSize);

private:
	struct FCandidate
	{
		FViewportTarget Target;
		float ScreenCoverage = 0.f;
	};

	void GatherCandidates(FEditorViewportClient* Client, TArray<FCandidate>& OutCandidates) const;

	void PruneDestroyed();

	/** Pops the smallest freed index if there is one, otherwise climbs to the next unused index. */
	int32 TakeIndex();

	TMap<int32, FViewportTarget> IndexToTarget;

	/** Indexes released by deleted items, kept as a min-heap so the smallest is reused first. */
	TArray<int32> FreedIndexes;

	/** The next never-used index, once FreedIndexes is empty. */
	int32 NextIndex = FirstIndex;

	TMap<FViewportTargetKey, int32> TargetToIndex;
	TOptional<FIntVector> OpenChunk;

	TArray<int32> VisibleIndexes;
};