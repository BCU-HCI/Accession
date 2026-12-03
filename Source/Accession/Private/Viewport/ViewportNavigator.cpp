// Copyright (C) HCI-BCU 2025. All rights reserved.

#include "Viewport/ViewportNavigator.h"
#include "Viewport/AccessionViewportSettings.h"
#include "AccessionLogging.h"
#include "AccessionAnalytics.h"

#include "Editor.h"
#include "EditorViewportClient.h"
#include "LevelEditorViewport.h"
#include "SEditorViewport.h"
#include "Engine/Selection.h"
#include "Engine/Canvas.h"
#include "Engine/Engine.h"
#include "Engine/Font.h"
#include "CanvasItem.h"
#include "CanvasTypes.h"
#include "SceneView.h"
#include "Debug/DebugDrawService.h"
#include "HAL/IConsoleManager.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Docking/TabManager.h"
#include "Widgets/Docking/SDockTab.h"
#include "ScopedTransaction.h"
#include "EngineUtils.h"

namespace ViewportNavigatorConstants
{
	/** How often the active viewport is re-resolved from Slate focus. */
	static constexpr float ResolveInterval = 0.2f;

	/** How often a still camera re-indexes, to pick up actors that were added, moved or deleted. */
	static constexpr double IdleRefreshInterval = 1.0;

	/** Colours shared with SIndexer on graph nodes, so 2D and 3D labels read the same. */
	static const FLinearColor LabelBackground(0.f, 0.f, 0.f, 0.8f);
	static const FLinearColor LabelBorder = FLinearColor::Gray;
	static const FLinearColor LabelFocusedBorder(1.f, 0.75f, 0.f, 1.f);
	static const FLinearColor LabelText = FLinearColor::White;

	/** Chunk labels (Chunked navigation) use blue, so a group reads differently from a single item. */
	static const FLinearColor ChunkLabelBackground(0.02f, 0.18f, 0.45f, 0.85f);
	static const FLinearColor ChunkLabelBorder(0.35f, 0.75f, 1.f, 1.f);
}

// Lifetime

void FAccessionViewportNavigator::Initialize()
{
	bLabelsVisible = GetDefault<UAccessionViewportSettings>()->bShowLabels;

	TickHandle = FTSTicker::GetCoreTicker().AddTicker(
		FTickerDelegate::CreateRaw(this, &FAccessionViewportNavigator::Tick));

	// "Editor" draws on every editor viewport's debug canvas; DrawLabels filters to the active one.
	DrawHandle = UDebugDrawService::Register(
		TEXT("Editor"),
		FDebugDrawDelegate::CreateRaw(this, &FAccessionViewportNavigator::DrawLabels));

	ConsoleCommands.Add(IConsoleManager::Get().RegisterConsoleCommand(
		TEXT("Accession.Viewport.LogIndexes"),
		TEXT("Logs every viewport item number in the active viewport's world, and what it points to."),
		FConsoleCommandDelegate::CreateRaw(this, &FAccessionViewportNavigator::LogIndexes),
		ECVF_Default));

	ConsoleCommands.Add(IConsoleManager::Get().RegisterConsoleCommand(
		TEXT("Accession.Viewport.ResetIndexes"),
		TEXT("Forgets every viewport item number in the active viewport's world, so numbering restarts from 0."),
		FConsoleCommandDelegate::CreateRaw(this, &FAccessionViewportNavigator::ResetIndexes),
		ECVF_Default));
}

void FAccessionViewportNavigator::Shutdown()
{
	if (TickHandle.IsValid())
	{
		FTSTicker::GetCoreTicker().RemoveTicker(TickHandle);
		TickHandle.Reset();
	}

	if (DrawHandle.IsValid())
	{
		UDebugDrawService::Unregister(DrawHandle);
		DrawHandle.Reset();
	}

	for (IConsoleObject* Command : ConsoleCommands)
	{
		IConsoleManager::Get().UnregisterConsoleObject(Command);
	}
	ConsoleCommands.Reset();

	States.Reset();
	WorldIndexers.Reset();
	LabelledClient = nullptr;
}

// Viewport Resolution

bool FAccessionViewportNavigator::IsClientAlive(const FEditorViewportClient* Client)
{
	return Client && GEditor && GEditor->GetAllViewportClients().Contains(const_cast<FEditorViewportClient*>(Client));
}

FEditorViewportClient* FAccessionViewportNavigator::ResolveActiveViewportClient()
{
	if (!GEditor || !FSlateApplication::IsInitialized())
		return nullptr;

	TSharedPtr<SWidget> ActiveContent;
	if (TSharedPtr<SDockTab> ActiveTab = FGlobalTabmanager::Get()->GetActiveTab())
	{
		ActiveContent = ActiveTab->GetContent();
	}

	// Graph editors have their own FOCUS / VIEW handling, never move a hidden 3D camera from one.
	if (ActiveContent.IsValid() && ActiveContent->GetType() == TEXT("SGraphEditor"))
		return nullptr;

	// Every viewport inside the active tab (several in a multi-pane layout).
	TArray<FEditorViewportClient*> Candidates;
	if (ActiveContent.IsValid())
	{
		for (FEditorViewportClient* Client : GEditor->GetAllViewportClients())
		{
			if (!Client)
				continue;

			const TSharedPtr<SEditorViewport> EditorViewport = Client->GetEditorViewportWidget();
			if (!EditorViewport.IsValid())
				continue;

			if (static_cast<SWidget*>(EditorViewport.Get()) == ActiveContent.Get())
			{
				Candidates.Add(Client);
				continue;
			}

			FWidgetPath Path;
			if (FSlateApplication::Get().FindPathToWidget(EditorViewport.ToSharedRef(), Path, EVisibility::Visible) &&
				Path.ContainsWidget(ActiveContent.Get()))
			{
				Candidates.Add(Client);
			}
		}
	}

	FEditorViewportClient* LastLevelClient = IsClientAlive(GCurrentLevelEditingViewportClient)
		? GCurrentLevelEditingViewportClient
		: nullptr;

	if (Candidates.Num() == 1)
		return Candidates[0];

	if (Candidates.Num() > 1)
	{
		// Prefer the pane the user last interacted with.
		const FViewport* ActiveViewport = GEditor->GetActiveViewport();
		for (FEditorViewportClient* Client : Candidates)
		{
			if (Client->Viewport == ActiveViewport)
				return Client;
		}

		if (LastLevelClient && Candidates.Contains(LastLevelClient))
			return LastLevelClient;

		return Candidates[0];
	}

	// The active tab has no viewport (e.g. Details or Outliner has focus): act on the last used level viewport.
	return LastLevelClient;
}

FAccessionViewportNavigator::FViewportState& FAccessionViewportNavigator::GetOrAddState(FEditorViewportClient* Client)
{
	if (TUniquePtr<FViewportState>* Existing = States.Find(Client))
		return **Existing;

	return *States.Add(Client, MakeUnique<FViewportState>());
}

FViewportTargetIndexer* FAccessionViewportNavigator::GetIndexer(FEditorViewportClient* Client)
{
	UWorld* World = Client ? Client->GetWorld() : nullptr;
	if (!World)
		return nullptr;

	const FObjectKey WorldKey(World);
	if (TUniquePtr<FViewportTargetIndexer>* Existing = WorldIndexers.Find(WorldKey))
		return Existing->Get();

	return WorldIndexers.Add(WorldKey, MakeUnique<FViewportTargetIndexer>()).Get();
}

FEditorViewportClient* FAccessionViewportNavigator::GetCommandClient(FViewportState*& OutState, FViewportTargetIndexer*& OutIndexer)
{
	OutState = nullptr;
	OutIndexer = nullptr;

	FEditorViewportClient* Client = ResolveActiveViewportClient();
	if (!Client)
	{
		UE_LOG(LogAccession, Display, TEXT("ViewportNavigator: No Active Viewport For Command."));
		return nullptr;
	}

	// Commands act where the user is looking, move the labels there too.
	SetLabelledClient(Client);

	OutState = &GetOrAddState(Client);
	OutIndexer = GetIndexer(Client);
	if (!OutIndexer)
		return nullptr;

	if (OutIndexer->Num() == 0)
	{
		OutIndexer->Refresh(Client, /*bFull*/ true);
		OutState->bNeedsRefresh = false;
		OutState->bFullRefresh = false;
		OutState->LastRefreshTime = FPlatformTime::Seconds();
	}

	return Client;
}

// Commands

bool FAccessionViewportNavigator::FocusIndex(int32 Index)
{
	FViewportState* State;
	FViewportTargetIndexer* Indexer;
	FEditorViewportClient* Client = GetCommandClient(State, Indexer);
	if (!Client)
		return false;

	// Any numbered item or chunk can be focused, including ones seen earlier but out of view now.
	const FViewportTarget* Target = Indexer->Find(Index);
	if (!Target)
	{
		UE_LOG(LogAccession, Display, TEXT("ViewportNavigator: No Item Numbered %d."), Index);
		return false;
	}

	const UAccessionViewportSettings* Settings = GetDefault<UAccessionViewportSettings>();

	// Recorded to the session analytics log, so study sessions show which navigation mode each command used.
	const FString ModeName = StaticEnum<EAccessionNavigationMode>()->GetNameStringByValue(static_cast<int64>(Settings->NavigationMode));

	OA_LOG(LogAccession, Log, TEXT("ViewportFocus"), TEXT("Mode=%s Index=%d Kind=%s Item=%s"),
		*ModeName, Index, Target->IsChunk() ? TEXT("Chunk") : TEXT("Item"), *Target->GetLabel());

	if (Target->IsChunk())
	{
		// Open the chunk: its items get their own numbers once the camera settles, however far away it is.
		Indexer->SetOpenChunk(Target->Cell);

		// Everything in the chunk is being framed, so none of it counts as blocking the view.
		TArray<const AActor*> Members;
		for (const TWeakObjectPtr<AActor>& Member : Target->Members)
		{
			if (const AActor* Actor = Member.Get())
			{
				Members.Add(Actor);
			}
		}

		State->Camera.FocusOnBox(Client, Target->GetBounds(), Members, Settings->ChunkViewPitch);
		State->FocusedIndex = Index;
		State->bNeedsRefresh = true;
		State->bFullRefresh = true;
		Client->Invalidate();

		return true;
	}

	// Keep the item's chunk open while focusing items in it, so its neighbours stay numbered individually.
	if (Settings->NavigationMode == EAccessionNavigationMode::Chunked)
	{
		Indexer->SetOpenChunk(FViewportTargetIndexer::GetCell(
			Target->GetBounds().GetCenter(), FMath::Max<double>(Settings->ChunkSize, 100.0)));
	}

	State->Camera.FocusOnBox(Client, Target->GetBounds(), { Target->Actor.Get() });
	State->FocusedIndex = Index;
	SelectTarget(Client, *Target);
	Client->Invalidate();

	return true;
}

void FAccessionViewportNavigator::SelectTarget(FEditorViewportClient* Client, const FViewportTarget& Target)
{
	if (!GEditor || !Client || !GetDefault<UAccessionViewportSettings>()->bSelectOnFocus)
		return;

	AActor* Actor = Target.Actor.Get();
	if (!Actor)
		return;

	// The editor selection only covers the level being edited; asset editor previews are left alone.
	if (Client->GetWorld() != GEditor->GetEditorWorldContext().World())
		return;

	if (!GEditor->CanSelectActor(Actor, /*bInSelected*/ true, /*bSelectEvenIfHidden*/ true))
		return;

	// Already the only selected actor: skip, so repeated focuses don't fill the undo history.
	USelection* Selection = GEditor->GetSelectedActors();
	if (Selection && Selection->Num() == 1 && Selection->IsSelected(Actor))
		return;

	const FScopedTransaction Transaction(NSLOCTEXT("Accession", "VoiceFocusSelect", "Voice Focus Select"));

	GEditor->SelectNone(/*bNoteSelectionChange*/ false, /*bDeselectBSPSurfs*/ true);
	GEditor->SelectActor(Actor, /*bInSelected*/ true, /*bNotify*/ true, /*bSelectEvenIfHidden*/ true);
}

bool FAccessionViewportNavigator::FocusStep(int32 Step)
{
	FViewportState* State;
	FViewportTargetIndexer* Indexer;
	FEditorViewportClient* Client = GetCommandClient(State, Indexer);
	if (!Client)
		return false;

	// Step through what is on screen; fall back to everything numbered if nothing is.
	const TArray<int32> Indexes = Indexer->GetVisibleIndexes().IsEmpty() ? Indexer->GetSortedIndexes() : Indexer->GetVisibleIndexes();
	if (Indexes.IsEmpty())
	{
		UE_LOG(LogAccession, Display, TEXT("ViewportNavigator: No Items To Step Through."));
		return false;
	}

	int32 Position = Indexes.Find(State->FocusedIndex);
	if (Position == INDEX_NONE)
	{
		// Nothing focused yet (or it left the view): NEXT starts at the first item, PREVIOUS at the last.
		Position = Step > 0 ? -1 : 0;
	}

	const int32 NextPosition = ((Position + Step) % Indexes.Num() + Indexes.Num()) % Indexes.Num();

	return FocusIndex(Indexes[NextPosition]);
}

bool FAccessionViewportNavigator::Back()
{
	FViewportState* State;
	FViewportTargetIndexer* Indexer;
	FEditorViewportClient* Client = GetCommandClient(State, Indexer);
	if (!Client)
		return false;

	if (!State->Camera.Back(Client))
	{
		UE_LOG(LogAccession, Display, TEXT("ViewportNavigator: No Camera History."));
		return false;
	}

	// Leaving the chunk: it goes back to showing one chunk number once the camera is far enough away.
	Indexer->SetOpenChunk(TOptional<FIntVector>());

	State->FocusedIndex = INDEX_NONE;
	State->bNeedsRefresh = true;
	State->bFullRefresh = true;
	return true;
}

bool FAccessionViewportNavigator::Orbit(float YawDegrees, float PitchDegrees)
{
	FViewportState* State;
	FViewportTargetIndexer* Indexer;
	FEditorViewportClient* Client = GetCommandClient(State, Indexer);
	if (!Client)
		return false;

	State->Camera.Orbit(Client, YawDegrees, PitchDegrees);
	return true;
}

bool FAccessionViewportNavigator::FrameOverview()
{
	FViewportState* State;
	FViewportTargetIndexer* Indexer;
	FEditorViewportClient* Client = GetCommandClient(State, Indexer);
	if (!Client)
		return false;

	const UAccessionViewportSettings* Settings = GetDefault<UAccessionViewportSettings>();

	// Everything that can be numbered, leaving out very large items (sky spheres, landscapes) that would dwarf the level.
	FBox Bounds(ForceInit);
	TArray<const AActor*> Actors;

	for (TActorIterator<AActor> It(Client->GetWorld()); It; ++It)
	{
		if (!FViewportTargetIndexer::IsIndexableActor(*It))
			continue;

		// Only what actually renders: actors with no visible geometry would stretch the view around empty space.
		const FBox ActorBounds = FViewportTargetIndexer::GetVisibleGeometryBounds(*It);
		if (ActorBounds.IsValid && ActorBounds.GetExtent().GetMax() <= Settings->MaxTargetExtent)
		{
			Bounds += ActorBounds;
			Actors.Add(*It);
		}
	}

	// Asset editor previews have no Outliner actors: use what is numbered in view instead.
	if (!Bounds.IsValid)
	{
		for (const int32 Index : Indexer->GetVisibleIndexes())
		{
			if (const FViewportTarget* Target = Indexer->Find(Index))
			{
				Bounds += Target->GetBounds();
				Actors.Add(Target->Actor.Get());
			}
		}
	}

	if (!Bounds.IsValid)
	{
		UE_LOG(LogAccession, Display, TEXT("ViewportNavigator: Nothing To Frame."));
		return false;
	}

	// Back to the outermost view: close any open chunk, so far chunks go back to one number each.
	Indexer->SetOpenChunk(TOptional<FIntVector>());

	const FString ModeName = StaticEnum<EAccessionNavigationMode>()->GetNameStringByValue(static_cast<int64>(Settings->NavigationMode));
	OA_LOG(LogAccession, Log, TEXT("ViewportOverview"), TEXT("Mode=%s Items=%d"), *ModeName, Actors.Num());

	// The pitch override marks this as a view of an area: it always reframes (never turn-only), and the fill-aware
	// ranking picks the side that makes the level fill the screen (side-on for a side-scrolling level).
	State->Camera.FocusOnBox(Client, Bounds, Actors, Settings->OverviewPitch);
	State->FocusedIndex = INDEX_NONE;
	State->bNeedsRefresh = true;
	State->bFullRefresh = true;
	return true;
}

void FAccessionViewportNavigator::ToggleLabels()
{
	bLabelsVisible = !bLabelsVisible;

	if (IsClientAlive(LabelledClient))
	{
		LabelledClient->Invalidate();
	}
}

void FAccessionViewportNavigator::CancelTransition(FEditorViewportClient* Client)
{
	if (TUniquePtr<FViewportState>* State = States.Find(Client))
	{
		(*State)->Camera.CancelTransition();
	}
}

void FAccessionViewportNavigator::LogIndexes()
{
	FViewportState* State;
	FViewportTargetIndexer* Indexer;
	FEditorViewportClient* Client = GetCommandClient(State, Indexer);
	if (!Client)
		return;

	UE_LOG(LogAccession, Display, TEXT("ViewportNavigator: %d Numbered Items In %s\n%s"),
		Indexer->Num(), *GetNameSafe(Client->GetWorld()), *Indexer->Describe());
}

void FAccessionViewportNavigator::ResetIndexes()
{
	FEditorViewportClient* Client = ResolveActiveViewportClient();
	FViewportTargetIndexer* Indexer = GetIndexer(Client);
	if (!Indexer)
		return;

	Indexer->Reset();

	FViewportState& State = GetOrAddState(Client);
	State.FocusedIndex = INDEX_NONE;
	State.bNeedsRefresh = true;
	State.bFullRefresh = true;

	UE_LOG(LogAccession, Display, TEXT("ViewportNavigator: Numbering Reset For %s."), *GetNameSafe(Client->GetWorld()));
}

// Tick

bool FAccessionViewportNavigator::Tick(float DeltaTime)
{
	PruneDeadClients();

	ResolveAccumulator += DeltaTime;
	if (ResolveAccumulator >= ViewportNavigatorConstants::ResolveInterval)
	{
		ResolveAccumulator = 0.f;

		// Labels stay where they are while no viewport resolves (a graph, popup or other panel briefly has focus),
		// and only move once the same new viewport is active at two checks in a row. Without this, a passing focus
		// change hid the labels for one check and brought them back at the next, which read as flicker.
		FEditorViewportClient* Resolved = ResolveActiveViewportClient();
		if (!Resolved || Resolved == LabelledClient)
		{
			PendingLabelledClient = nullptr;
		}
		else if (Resolved == PendingLabelledClient)
		{
			PendingLabelledClient = nullptr;
			SetLabelledClient(Resolved);
		}
		else
		{
			PendingLabelledClient = Resolved;
		}
	}

	for (TPair<FEditorViewportClient*, TUniquePtr<FViewportState>>& Pair : States)
	{
		Pair.Value->Camera.Tick(Pair.Key, DeltaTime);
	}

	if (LabelledClient)
	{
		UpdateIndexing(LabelledClient, GetOrAddState(LabelledClient));
	}

	return true;
}

void FAccessionViewportNavigator::UpdateIndexing(FEditorViewportClient* Client, FViewportState& State)
{
	const double Now = FPlatformTime::Seconds();
	const FViewportCameraPose Pose = FViewportCameraPose::Capture(Client);

	// Numbers are only re-assigned once the camera is still, so they never change while the user is reading them.
	if (!Pose.NearlyEquals(State.LastObservedPose))
	{
		State.LastObservedPose = Pose;
		State.LastMovedTime = Now;
		State.bNeedsRefresh = true;
		State.bFullRefresh = true;
		return;
	}

	if (State.Camera.IsTransitioning())
		return;

	const bool bSettled = (Now - State.LastMovedTime) >= GetDefault<UAccessionViewportSettings>()->SettleDelaySeconds;
	const bool bIdleRefreshDue = (Now - State.LastRefreshTime) >= ViewportNavigatorConstants::IdleRefreshInterval;

	if (bSettled && (State.bNeedsRefresh || bIdleRefreshDue))
	{
		if (FViewportTargetIndexer* Indexer = GetIndexer(Client))
		{
			Indexer->Refresh(Client, State.bFullRefresh);
		}
		State.bNeedsRefresh = false;
		State.bFullRefresh = false;
		State.LastRefreshTime = Now;

		if (bLabelsVisible)
		{
			Client->Invalidate();
		}
	}
}

void FAccessionViewportNavigator::PruneDeadClients()
{
	for (auto It = States.CreateIterator(); It; ++It)
	{
		if (!IsClientAlive(It.Key()))
		{
			It.RemoveCurrent();
		}
	}

	for (auto It = WorldIndexers.CreateIterator(); It; ++It)
	{
		if (!It.Key().ResolveObjectPtr())
		{
			It.RemoveCurrent();
		}
	}

	if (LabelledClient && !IsClientAlive(LabelledClient))
	{
		LabelledClient = nullptr;
	}

	if (PendingLabelledClient && !IsClientAlive(PendingLabelledClient))
	{
		PendingLabelledClient = nullptr;
	}
}

void FAccessionViewportNavigator::SetLabelledClient(FEditorViewportClient* NewClient)
{
	if (NewClient == LabelledClient)
		return;

	// Redraw the old viewport so its labels disappear.
	if (IsClientAlive(LabelledClient))
	{
		LabelledClient->Invalidate();
	}

	LabelledClient = NewClient;

	// Should be rare. If this repeats while nothing is happening, the active viewport is flipping.
	UE_LOG(LogAccession, Log, TEXT("ViewportNavigator: Labels Moved To Viewport %p."), NewClient);

	if (LabelledClient)
	{
		FViewportState& State = GetOrAddState(LabelledClient);
		State.bNeedsRefresh = true;
		State.bFullRefresh = true;
		LabelledClient->Invalidate();
	}
}

// Labels

void FAccessionViewportNavigator::DrawLabels(UCanvas* Canvas, APlayerController* PlayerController)
{
	if (!bLabelsVisible || !Canvas || !Canvas->SceneView || !Canvas->SceneView->Family || !GEngine)
		return;

	if (!IsClientAlive(LabelledClient) ||
		Canvas->SceneView->Family->RenderTarget != static_cast<const FRenderTarget*>(LabelledClient->Viewport))
		return;

	const TUniquePtr<FViewportState>* StatePtr = States.Find(LabelledClient);
	if (!StatePtr)
		return;

	const FViewportState& State = **StatePtr;
	const FSceneView& View = *Canvas->SceneView;

	const FViewportTargetIndexer* Indexer = GetIndexer(LabelledClient);
	if (!Indexer)
		return;

	UFont* Font = GEngine->GetLargeFont();
	if (!Font)
		return;

	const float Scale = GetDefault<UAccessionViewportSettings>()->LabelScale;
	const float Padding = 4.f * Scale;
	const float TextHeight = Font->GetMaxCharHeight() * Scale;

	TArray<FBox2D> PlacedLabels;

	for (const int32 Index : Indexer->GetVisibleIndexes())
	{
		const FViewportTarget* Target = Indexer->Find(Index);
		if (!Target)
			continue;

		const FBox Bounds = Target->GetBounds();
		if (!Bounds.IsValid)
			continue;

		// Project the item centre into canvas space (same maths as UCanvas::Project, without its behind-camera clamping).
		const FVector4 ScreenPoint = View.WorldToScreen(Bounds.GetCenter());
		if (ScreenPoint.W <= UE_KINDA_SMALL_NUMBER)
			continue;

		const FVector2D Ndc(ScreenPoint.X / ScreenPoint.W, ScreenPoint.Y / ScreenPoint.W);
		if (FMath::Abs(Ndc.X) > 1.0 || FMath::Abs(Ndc.Y) > 1.0)
			continue;

		const FVector2D Anchor(
			Canvas->OrgX + (Ndc.X * 0.5 + 0.5) * Canvas->ClipX,
			Canvas->OrgY + (-Ndc.Y * 0.5 + 0.5) * Canvas->ClipY);

		const FString Text = FString::FromInt(Index);
		const float TextWidth = Font->GetStringSize(*Text) * Scale;

		const FVector2D BoxSize(FMath::Max(TextWidth, TextHeight) + Padding * 2.f, TextHeight + Padding * 2.f);
		FVector2D BoxPos = Anchor - BoxSize * 0.5;

		// Nudge overlapping labels downwards so every number stays readable.
		for (int32 Attempt = 0; Attempt < 6; ++Attempt)
		{
			const FBox2D Candidate(BoxPos, BoxPos + BoxSize);
			const bool bOverlaps = PlacedLabels.ContainsByPredicate([&Candidate](const FBox2D& Placed)
				{ return Placed.Intersect(Candidate); });
			if (!bOverlaps)
				break;

			BoxPos.Y += BoxSize.Y + 2.0;
		}
		PlacedLabels.Add(FBox2D(BoxPos, BoxPos + BoxSize));

		const bool bFocused = Index == State.FocusedIndex;
		const bool bChunk = Target->IsChunk();

		FCanvasTileItem Background(BoxPos, BoxSize, bChunk ? ViewportNavigatorConstants::ChunkLabelBackground : ViewportNavigatorConstants::LabelBackground);
		Background.BlendMode = SE_BLEND_Translucent;
		Canvas->DrawItem(Background);

		FCanvasBoxItem Border(BoxPos, BoxSize);
		Border.SetColor(bFocused ? ViewportNavigatorConstants::LabelFocusedBorder
			: bChunk ? ViewportNavigatorConstants::ChunkLabelBorder
			: ViewportNavigatorConstants::LabelBorder);
		Border.LineThickness = (bFocused ? 3.f : 1.5f) * Scale;
		Canvas->DrawItem(Border);

		FCanvasTextItem Label(BoxPos + BoxSize * 0.5, FText::FromString(Text), Font, ViewportNavigatorConstants::LabelText);
		Label.bCentreX = true;
		Label.bCentreY = true;
		Label.Scale = FVector2D(Scale, Scale);
		Canvas->DrawItem(Label);
	}
}