// Copyright (C) HCI-BCU 2025. All rights reserved.

#include "Viewport/ViewportCameraController.h"
#include "Viewport/AccessionViewportSettings.h"
#include "AccessionLogging.h"

#include "EditorViewportClient.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "CollisionQueryParams.h"
#include "CollisionShape.h"
#include "EngineUtils.h"
#include "Components/MeshComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "GameFramework/Volume.h"
#include "Viewport/ViewportTargetIndexer.h"
#include "Components/PrimitiveComponent.h"


// Framing Helpers

namespace ViewportFraming
{
	/** Corners must sit at least this far in front of the camera, so nothing is clipped by the near plane. */
	static constexpr double NearMargin = 20.0;

	/** Gap left between the camera and an occluder when the camera has to be pulled in front of it. */
	static constexpr double OccluderMargin = 25.0;

	/** Radius of the sphere swept along the camera path, so the camera never hugs a wall or squeezes through a gap. */
	static constexpr double CameraProbeRadius = 12.0;

	/**
	 * View ranking, in degrees of turning: the cost of a view where the item fills none of what it fills in the best view
	 * (scaled by Framing Fill Preference), and the cost of moving the camera one framing distance.
	 */
	static constexpr double FillCostDegrees = 120.0;
	static constexpr double MoveCostDegrees = 15.0;

	/** Mesh bounds used as occluders are shrunk by this, as meshes rarely fill their box (e.g. a tree's canopy). */
	static constexpr double MeshBoundsScale = 0.8;

	/** Tangents of the half field of view, shrunk by the framing padding so the item does not touch the edges. */
	struct FLens
	{
		double TanHalfH = 1.0;
		double TanHalfV = 1.0;
	};

	static FLens GetLens(const FEditorViewportClient* Client, double Padding)
	{
		const FIntPoint ViewSize = Client->Viewport ? Client->Viewport->GetSizeXY() : FIntPoint(16, 9);
		const double Aspect = ViewSize.Y > 0 ? double(ViewSize.X) / double(ViewSize.Y) : 16.0 / 9.0;

		// Editor perspective FOV is horizontal.
		const double HalfH = FMath::DegreesToRadians(FMath::Clamp<double>(Client->ViewFOV, 5.0, 170.0) * 0.5);

		FLens Lens;
		Lens.TanHalfH = FMath::Tan(HalfH) / FMath::Max(Padding, 1.0);
		Lens.TanHalfV = Lens.TanHalfH / Aspect;
		return Lens;
	}

	/** Calls Func(Forward, Right, Up) offsets of each of the 8 box corners, in the camera basis of Rotation. */
	template <typename FuncType>
	static void ForEachCornerInView(const FBox& Box, const FRotator& Rotation, FuncType&& Func)
	{
		const FRotationMatrix Basis(Rotation);
		const FVector Forward = Basis.GetUnitAxis(EAxis::X);
		const FVector Right = Basis.GetUnitAxis(EAxis::Y);
		const FVector Up = Basis.GetUnitAxis(EAxis::Z);

		const FVector Extent = Box.GetExtent();
		for (int32 Corner = 0; Corner < 8; ++Corner)
		{
			const FVector Offset = Extent * FVector(
				(Corner & 1) ? 1.0 : -1.0,
				(Corner & 2) ? 1.0 : -1.0,
				(Corner & 4) ? 1.0 : -1.0);

			Func(FVector::DotProduct(Offset, Forward), FVector::DotProduct(Offset, Right), FVector::DotProduct(Offset, Up));
		}
	}

	/** Smallest distance back from the box centre (along Rotation) that keeps every corner in front of the camera. */
	static double GetNearDistance(const FBox& Box, const FRotator& Rotation)
	{
		double Distance = NearMargin;
		ForEachCornerInView(Box, Rotation, [&Distance](double X, double, double)
			{ Distance = FMath::Max(Distance, NearMargin - X); });
		return Distance;
	}

	/** Most parts used to describe a shape; beyond this only the largest are kept, which still define its outline. */
	static constexpr int32 MaxFramingParts = 512;

	static void AddBoxCorners(const FBox& Box, TArray<FVector>& OutPoints)
	{
		for (int32 Corner = 0; Corner < 8; ++Corner)
		{
			OutPoints.Add(FVector(
				(Corner & 1) ? Box.Max.X : Box.Min.X,
				(Corner & 2) ? Box.Max.Y : Box.Min.Y,
				(Corner & 4) ? Box.Max.Z : Box.Min.Z));
		}
	}

	/**
	 * Points describing the shape to frame: the corners of each visible part of the target actors, clipped to Box
	 * (a chunk clips a large floor to its cell). Framing these instead of the one box around everything means its empty
	 * corners, and actors with nothing visible (lights, Player Start, volumes), don't push the camera back.
	 * Falls back to Box's corners when the actors have no visible parts.
	 */
	static void GatherFramingPoints(const FBox& Box, const TArray<const AActor*>& TargetActors, TArray<FVector>& OutPoints)
	{
		TArray<FBox> Parts;
		for (const AActor* Actor : TargetActors)
		{
			if (!::IsValid(Actor) || Actor->IsA<AVolume>())
				continue;

			Actor->ForEachComponent<UPrimitiveComponent>(/*bIncludeFromChildActors*/ true, [&](const UPrimitiveComponent* Component)
				{
					if (!FViewportTargetIndexer::IsVisibleGeometry(Component))
						return;

					const FBox Part = Component->Bounds.GetBox().Overlap(Box);
					if (Part.IsValid)
						Parts.Add(Part); });
		}

		if (Parts.Num() > MaxFramingParts)
		{
			Parts.Sort([](const FBox& A, const FBox& B)
				{ return A.GetExtent().SizeSquared() > B.GetExtent().SizeSquared(); });
			Parts.SetNum(MaxFramingParts);
		}

		for (const FBox& Part : Parts)
		{
			AddBoxCorners(Part, OutPoints);
		}

		if (OutPoints.IsEmpty())
		{
			AddBoxCorners(Box, OutPoints);
		}
	}

	/** A camera framing for one view direction: the point it looks through, and how far back from it the camera sits. */
	struct FFraming
	{
		FVector Target = FVector::ZeroVector;
		double Distance = 0.0;
	};

	/**
	 * The closest framing of the points looking along Rotation, with the camera also shifted sideways and up / down so the
	 * points sit centred in the view. Exact: in view space (X forward, Y right, Z up, relative to Pivot) a point is in
	 * view when |Y - S| <= TanH * (D + X). The smallest D over the shift S is (A + B) / 2 at S = TanH * (A - B) / 2, with
	 * A = max(Y / TanH - X) and B = max(-Y / TanH - X); likewise vertically. The larger of the two distances wins.
	 */
	static FFraming GetFraming(const TArray<FVector>& Points, const FVector& Pivot, const FRotator& Rotation, const FLens& Lens)
	{
		const FRotationMatrix Basis(Rotation);
		const FVector Forward = Basis.GetUnitAxis(EAxis::X);
		const FVector Right = Basis.GetUnitAxis(EAxis::Y);
		const FVector Up = Basis.GetUnitAxis(EAxis::Z);

		const double Lowest = -TNumericLimits<double>::Max();
		double A = Lowest, B = Lowest, C = Lowest, E = Lowest;
		double Near = NearMargin;

		for (const FVector& Point : Points)
		{
			const FVector Offset = Point - Pivot;
			const double X = FVector::DotProduct(Offset, Forward);
			const double Y = FVector::DotProduct(Offset, Right);
			const double Z = FVector::DotProduct(Offset, Up);

			A = FMath::Max(A, Y / Lens.TanHalfH - X);
			B = FMath::Max(B, -Y / Lens.TanHalfH - X);
			C = FMath::Max(C, Z / Lens.TanHalfV - X);
			E = FMath::Max(E, -Z / Lens.TanHalfV - X);
			Near = FMath::Max(Near, NearMargin - X);
		}

		FFraming Framing;
		if (Points.IsEmpty())
		{
			Framing.Target = Pivot;
			Framing.Distance = NearMargin;
			return Framing;
		}

		Framing.Distance = FMath::Max3((A + B) * 0.5, (C + E) * 0.5, Near);
		Framing.Target = Pivot + Right * (Lens.TanHalfH * (A - B) * 0.5) + Up * (Lens.TanHalfV * (C - E) * 0.5);
		return Framing;
	}

	/** True if every point is in front of a camera at Location looking along Rotation, and inside its view. */
	static bool IsAllInView(const TArray<FVector>& Points, const FVector& Location, const FRotator& Rotation, const FLens& Lens)
	{
		const FRotationMatrix Basis(Rotation);
		const FVector Forward = Basis.GetUnitAxis(EAxis::X);
		const FVector Right = Basis.GetUnitAxis(EAxis::Y);
		const FVector Up = Basis.GetUnitAxis(EAxis::Z);

		for (const FVector& Point : Points)
		{
			const FVector Offset = Point - Location;
			const double Depth = FVector::DotProduct(Offset, Forward);
			if (Depth < NearMargin ||
				FMath::Abs(FVector::DotProduct(Offset, Right)) > Lens.TanHalfH * Depth ||
				FMath::Abs(FVector::DotProduct(Offset, Up)) > Lens.TanHalfV * Depth)
				return false;
		}
		return true;
	}

	/** Points on the item tested for line of sight: centre, top, and the middle of each side. Bottom is skipped, as it usually rests on the floor. */
	static void GetSamplePoints(const FBox& Box, TArray<FVector>& OutSamples)
	{
		const FVector Centre = Box.GetCenter();
		const FVector Half = Box.GetExtent() * 0.5;

		OutSamples = {
			Centre,
			Centre + FVector(0.0, 0.0, Half.Z),
			Centre + FVector(Half.X, 0.0, 0.0),
			Centre - FVector(Half.X, 0.0, 0.0),
			Centre + FVector(0.0, Half.Y, 0.0),
			Centre - FVector(0.0, Half.Y, 0.0),
		};
	}

	/**
 * Segment vs axis aligned box (slab test).
 * @param OutTime Fraction 0..1 along A->B where the segment enters the box (0 if A is inside).
 */
	static bool SegmentBoxHit(const FBox& Box, const FVector& A, const FVector& B, double& OutTime)
	{
		const FVector Delta = B - A;
		double TMin = 0.0, TMax = 1.0;

		for (int32 Axis = 0; Axis < 3; ++Axis)
		{
			if (FMath::Abs(Delta[Axis]) < UE_SMALL_NUMBER)
			{
				if (A[Axis] < Box.Min[Axis] || A[Axis] > Box.Max[Axis])
					return false;
				continue;
			}

			double T1 = (Box.Min[Axis] - A[Axis]) / Delta[Axis];
			double T2 = (Box.Max[Axis] - A[Axis]) / Delta[Axis];
			if (T1 > T2)
				Swap(T1, T2);

			TMin = FMath::Max(TMin, T1);
			TMax = FMath::Min(TMax, T2);
			if (TMin > TMax)
				return false;
		}

		OutTime = TMin;
		return true;
	}

	/**
	 * Line of sight tests between a focused item and candidate camera positions.
	 *
	 * Blockers are found two ways:
	 *  - Collision: traces on the Visibility channel, run in BOTH directions. A one-way trace misses single-sided
	 *    geometry seen from behind (planes, landscape from below) and anything the trace starts inside.
	 *  - Meshes without Visibility collision (foliage, props with collision off): tested against their oriented bounds.
	 *    Instanced meshes (foliage) are tested per instance.
	 */
	class FLineOfSight
	{
	public:
		FLineOfSight(UWorld* InWorld, const FBox& InTargetBox, const TArray<const AActor*>& TargetActors, double SearchRadius)
			: World(InWorld), TargetBox(InTargetBox), Params(SCENE_QUERY_STAT(AccessionFocusLineOfSight), /*bTraceComplex*/ true)
		{
			// The item itself (and anything framed with it) never counts as being in the way.
			for (const AActor* Actor : TargetActors)
			{
				if (Actor)
				{
					Params.AddIgnoredActor(Actor);
				}
			}

			Probe = FCollisionShape::MakeSphere(CameraProbeRadius);

			if (GetDefault<UAccessionViewportSettings>()->bMeshBoundsOcclusion)
			{
				GatherMeshOccluders(TargetActors, SearchRadius);
			}
		}

		/**
		 * @return Number of samples with a clear line to the camera.
		 *         0 if the camera path from the item's centre is blocked, or the camera would sit inside or against geometry.
		 */
		int32 CountVisibleSamples(const TArray<FVector>& Samples, const FVector& CameraLocation) const
		{
			// Samples[0] is the centre: the camera looks at it and the label sits on it.
			if (IsCameraPathBlocked(CameraLocation))
				return 0;

			int32 Visible = 1;
			for (int32 i = 1; i < Samples.Num(); ++i)
			{
				Visible += IsSegmentBlocked(Samples[i], CameraLocation) ? 0 : 1;
			}
			return Visible;
		}

		/** @return Distance from the item's centre to the nearest blocker on the way to the camera, or a negative value if clear. */
		double GetBlockingDistance(const FVector& CameraLocation) const
		{
			const FVector Centre = TargetBox.GetCenter();
			const FVector Start = GetExitPoint(CameraLocation);
			const double PathLength = FVector::Dist(Start, CameraLocation);

			double Nearest = -1.0;
			auto Consider = [&Nearest](double Distance)
				{
					if (Distance >= 0.0 && (Nearest < 0.0 || Distance < Nearest))
						Nearest = Distance;
				};

			FHitResult Hit;
			if (World->LineTraceSingleByChannel(Hit, Start, CameraLocation, ECC_Visibility, Params))
				Consider(Hit.Distance);

			// Geometry only visible from the camera side (e.g. single-sided walls facing away from the item).
			if (World->LineTraceSingleByChannel(Hit, CameraLocation, Start, ECC_Visibility, Params))
				Consider(PathLength - Hit.Distance);

			const double MeshTime = FindMeshOccluder(Start, CameraLocation);
			if (MeshTime >= 0.0)
				Consider(MeshTime * PathLength);

			return Nearest < 0.0 ? -1.0 : FVector::Dist(Centre, Start) + Nearest;
		}

	private:
		struct FMeshOccluder
		{
			FTransform Transform;
			FBox LocalBox;
		};

		bool IsSegmentBlocked(const FVector& A, const FVector& B) const
		{
			if (World->LineTraceTestByChannel(A, B, ECC_Visibility, Params) ||
				World->LineTraceTestByChannel(B, A, ECC_Visibility, Params))
				return true;

			return FindMeshOccluder(A, B) >= 0.0;
		}

		bool IsCameraPathBlocked(const FVector& CameraLocation) const
		{
			const FVector Start = GetExitPoint(CameraLocation);

			// Sweeps start penetrating when the camera is inside geometry, so this also rejects embedded cameras.
			if (World->SweepTestByChannel(Start, CameraLocation, FQuat::Identity, ECC_Visibility, Probe, Params) ||
				World->SweepTestByChannel(CameraLocation, Start, FQuat::Identity, ECC_Visibility, Probe, Params))
				return true;

			return FindMeshOccluder(Start, CameraLocation) >= 0.0;
		}

		/** @return Fraction 0..1 along A->B of the first non-colliding mesh hit, or a negative value if none. */
		double FindMeshOccluder(const FVector& A, const FVector& B) const
		{
			double Nearest = -1.0;
			for (const FMeshOccluder& Occluder : MeshOccluders)
			{
				// Fractions along the segment are unchanged by the (affine) transform into the mesh's local space.
				double Time;
				if (SegmentBoxHit(Occluder.LocalBox,
					Occluder.Transform.InverseTransformPosition(A),
					Occluder.Transform.InverseTransformPosition(B),
					Time) &&
					(Nearest < 0.0 || Time < Nearest))
				{
					Nearest = Time;
				}
			}
			return Nearest;
		}

		/** Point just outside the item's box, on the line from its centre to the camera. Path checks start here, not inside the item. */
		FVector GetExitPoint(const FVector& CameraLocation) const
		{
			const FVector Centre = TargetBox.GetCenter();
			const FVector Direction = (CameraLocation - Centre).GetSafeNormal();
			const FVector Extent = TargetBox.GetExtent();

			double ToSurface = TNumericLimits<double>::Max();
			for (int32 Axis = 0; Axis < 3; ++Axis)
			{
				if (FMath::Abs(Direction[Axis]) > UE_SMALL_NUMBER)
				{
					ToSurface = FMath::Min(ToSurface, Extent[Axis] / FMath::Abs(Direction[Axis]));
				}
			}

			if (ToSurface == TNumericLimits<double>::Max())
				ToSurface = 0.0;

			return Centre + Direction * (ToSurface + CameraProbeRadius + 1.0);
		}

		static FBox ShrinkBox(const FBox& Box)
		{
			return FBox::BuildAABB(Box.GetCenter(), Box.GetExtent() * MeshBoundsScale);
		}

		void GatherMeshOccluders(const TArray<const AActor*>& TargetActors, double SearchRadius)
		{
			const FSphere SearchSphere(TargetBox.GetCenter(), SearchRadius);
			const double MaxExtent = GetDefault<UAccessionViewportSettings>()->MaxTargetExtent;

			for (TActorIterator<AActor> It(World); It; ++It)
			{
				AActor* Actor = *It;
				if (!::IsValid(Actor) || Actor->IsHiddenEd() || Actor->IsA<AVolume>() || TargetActors.Contains(Actor))
					continue;

				Actor->ForEachComponent<UMeshComponent>(false, [&](UMeshComponent* Mesh)
					{
						if (!Mesh->IsRegistered() || !Mesh->IsVisible() || Mesh->IsEditorOnly() || Mesh->IsVisualizationComponent())
							return;

						// Meshes that block Visibility are already found by the traces.
						if (Mesh->IsQueryCollisionEnabled() && Mesh->GetCollisionResponseToChannel(ECC_Visibility) == ECR_Block)
							return;

						if (!Mesh->Bounds.GetSphere().Intersects(SearchSphere))
							return;

						if (const UInstancedStaticMeshComponent* Instanced = Cast<UInstancedStaticMeshComponent>(Mesh))
						{
							const UStaticMesh* StaticMesh = Instanced->GetStaticMesh();
							if (!StaticMesh)
								return;

							const FBoxSphereBounds MeshBounds = StaticMesh->GetBounds();
							const FBox InstanceBox = ShrinkBox(MeshBounds.GetBox());

							for (int32 Instance = 0; Instance < Instanced->GetInstanceCount(); ++Instance)
							{
								FTransform InstanceTransform;
								if (!Instanced->GetInstanceTransform(Instance, InstanceTransform, /*bWorldSpace*/ true))
									continue;

								const double Reach = SearchRadius + MeshBounds.SphereRadius * InstanceTransform.GetMaximumAxisScale();
								if (FVector::DistSquared(InstanceTransform.GetLocation(), SearchSphere.Center) <= FMath::Square(Reach))
								{
									MeshOccluders.Add({ InstanceTransform, InstanceBox });
								}
							}
							return;
						}

						// Very large meshes (sky spheres, backdrops) would block every view.
						if (Mesh->Bounds.SphereRadius > MaxExtent)
							return;

						MeshOccluders.Add({ Mesh->GetComponentTransform(), ShrinkBox(Mesh->CalcBounds(FTransform::Identity).GetBox()) }); });
			}
		}

		UWorld* World;
		FBox TargetBox;
		FCollisionQueryParams Params;
		FCollisionShape Probe;
		TArray<FMeshOccluder> MeshOccluders;
	};

	/** Area of the convex hull of a set of 2D points (Andrew's monotone chain, then the shoelace formula). */
	static double ConvexHullArea(TArray<FVector2D> Points)
	{
		if (Points.Num() < 3)
			return 0.0;

		Points.Sort([](const FVector2D& A, const FVector2D& B)
			{ return A.X < B.X || (A.X == B.X && A.Y < B.Y); });

		auto Cross = [](const FVector2D& O, const FVector2D& A, const FVector2D& B)
			{
				return (A.X - O.X) * (B.Y - O.Y) - (A.Y - O.Y) * (B.X - O.X);
			};

		TArray<FVector2D> Hull;
		Hull.SetNum(Points.Num() * 2);
		int32 Count = 0;

		for (int32 i = 0; i < Points.Num(); ++i)
		{
			while (Count >= 2 && Cross(Hull[Count - 2], Hull[Count - 1], Points[i]) <= 0.0)
				--Count;
			Hull[Count++] = Points[i];
		}

		for (int32 i = Points.Num() - 2, Lower = Count + 1; i >= 0; --i)
		{
			while (Count >= Lower && Cross(Hull[Count - 2], Hull[Count - 1], Points[i]) <= 0.0)
				--Count;
			Hull[Count++] = Points[i];
		}

		double Area = 0.0;
		for (int32 i = 0; i < Count - 1; ++i)
		{
			Area += Hull[i].X * Hull[i + 1].Y - Hull[i + 1].X * Hull[i].Y;
		}
		return FMath::Abs(Area) * 0.5;
	}

	/**
	 * Fraction of the view (0 - 1) the shape covers, seen from a camera at Location looking along Rotation: the area
	 * of the outline (convex hull) of its projected points. Unlike distance alone, this tells a long item seen side-on
	 * (spanning the width) from the same item seen end-on or diagonally (a thin strip with empty corners).
	 */
	static double GetScreenFill(const TArray<FVector>& Points, const FVector& Location, const FRotator& Rotation, const FLens& Lens)
	{
		const FRotationMatrix Basis(Rotation);
		const FVector Forward = Basis.GetUnitAxis(EAxis::X);
		const FVector Right = Basis.GetUnitAxis(EAxis::Y);
		const FVector Up = Basis.GetUnitAxis(EAxis::Z);

		TArray<FVector2D> Projected;
		Projected.Reserve(Points.Num());

		for (const FVector& Point : Points)
		{
			// View space to normalised screen coordinates (-1 to 1 across the view).
			const FVector Offset = Point - Location;
			const double Depth = FMath::Max(FVector::DotProduct(Offset, Forward), 1.0);
			Projected.Add(FVector2D(
				FVector::DotProduct(Offset, Right) / (Depth * Lens.TanHalfH),
				FVector::DotProduct(Offset, Up) / (Depth * Lens.TanHalfV)));
		}

		// The view is 2 x 2 in normalised coordinates.
		return ConvexHullArea(MoveTemp(Projected)) / 4.0;
	}

	/** A possible camera view of the item, and how it ranks. */
	struct FCandidateView
	{
		FRotator Rotation;

		/** Degrees of turning away from the current direction (pitch changes weighted, see GetCandidateViews). */
		double TurnCost = 0.0;

		/** Framing, screen fill and resulting pose, filled in by FindClearFraming. */
		FFraming Framing;
		double Fill = 0.0;
		FViewportCameraPose Pose;

		double Cost = 0.0;
	};

	/**
	 * Views to consider: yaws around the current direction, plus views square-on to the item's (axis aligned) box,
	 * which make long items span the width of the screen. Alternative pitches are fixed angles around FocusPitch, never
	 * offsets from the current pitch, so repeated focuses cannot drift towards a top-down or upward view.
	 */
	static void GetCandidateViews(const FRotator& Preferred, float FocusPitch, float MaxPitch, TArray<FCandidateView>& OutViews)
	{
		static const double YawOffsets[] = { 0.0, 30.0, -30.0, 60.0, -60.0, 90.0, -90.0, 135.0, -135.0, 180.0 };
		static const double AxisYaws[] = { 0.0, 90.0, 180.0, -90.0 };

		TArray<double> Yaws;
		for (const double Offset : YawOffsets)
		{
			Yaws.Add(FRotator::NormalizeAxis(Preferred.Yaw + Offset));
		}
		for (const double AxisYaw : AxisYaws)
		{
			if (!Yaws.ContainsByPredicate([AxisYaw](double Yaw)
				{ return FMath::Abs(FRotator::NormalizeAxis(Yaw - AxisYaw)) < 1.0; }))
			{
				Yaws.Add(AxisYaw);
			}
		}

		// Negative pitch looks down, i.e. raises the camera, which clears most low occluders (furniture, walls, foliage).
		const double Pitches[] = { Preferred.Pitch, FocusPitch - 20.0, FocusPitch - 40.0, FocusPitch + 15.0 };

		for (const double Yaw : Yaws)
		{
			for (const double Pitch : Pitches)
			{
				FCandidateView View;
				View.Rotation = FRotator(FMath::Clamp<double>(Pitch, -MaxPitch, MaxPitch), Yaw, 0.0);

				if (OutViews.ContainsByPredicate([&View](const FCandidateView& Existing)
					{ return Existing.Rotation.Equals(View.Rotation, 1.0); }))
					continue;

				// Looking further down is preferred over swinging round, looking up from below is the last resort.
				const double PitchDelta = View.Rotation.Pitch - Preferred.Pitch;
				const double PitchCost = PitchDelta <= 0.0 ? FMath::Abs(PitchDelta) * 0.75 : PitchDelta * 2.0;

				View.TurnCost = FMath::Abs(FRotator::NormalizeAxis(Yaw - Preferred.Yaw)) + PitchCost;
				OutViews.Add(View);
			}
		}
	}

	/** The most of the screen the item can fill: the best screen fill over every candidate view, each framed tightly. */
	static double GetBestFill(const TArray<FVector>& Points, const FVector& Pivot, const FRotator& Preferred, float FocusPitch, float MaxPitch, const FLens& Lens)
	{
		TArray<FCandidateView> Views;
		GetCandidateViews(Preferred, FocusPitch, MaxPitch, Views);

		double BestFill = 0.0;
		for (const FCandidateView& View : Views)
		{
			const FFraming Framing = GetFraming(Points, Pivot, View.Rotation, Lens);
			const FVector Location = Framing.Target - View.Rotation.Vector() * Framing.Distance;
			BestFill = FMath::Max(BestFill, GetScreenFill(Points, Location, View.Rotation, Lens));
		}
		return BestFill;
	}

	/** Camera Distance back from Target along Rotation, looking at Target. */
	static FViewportCameraPose MakePose(const FViewportCameraPose& Base, const FVector& Target, const FRotator& Rotation, double Distance)
	{
		FViewportCameraPose Pose = Base;
		Pose.Rotation = Rotation;
		Pose.Location = Target - Rotation.Vector() * Distance;
		Pose.LookAt = Target;
		return Pose;
	}
}

// FViewportCameraPose

FViewportCameraPose FViewportCameraPose::Capture(const FEditorViewportClient* Client)
{
	FViewportCameraPose Pose;
	Pose.Location = Client->GetViewLocation();
	Pose.Rotation = Client->GetViewRotation();
	Pose.LookAt = Client->GetLookAtLocation();
	Pose.OrthoZoom = Client->GetOrthoZoom();
	return Pose;
}

void FViewportCameraPose::Apply(FEditorViewportClient* Client) const
{
	Client->SetViewLocation(Location);
	Client->SetViewRotation(Rotation);
	Client->SetLookAtLocation(LookAt, /*bRecalculateView*/ false);

	if (Client->IsOrtho())
	{
		Client->SetOrthoZoom(OrthoZoom);
	}

	Client->Invalidate();
}

bool FViewportCameraPose::NearlyEquals(const FViewportCameraPose& Other, double LocationTolerance, double RotationTolerance) const
{
	return Location.Equals(Other.Location, LocationTolerance) &&
		Rotation.Equals(Other.Rotation, RotationTolerance) &&
		FMath::IsNearlyEqual(OrthoZoom, Other.OrthoZoom, 1.f);
}

FViewportCameraPose FViewportCameraPose::Blend(const FViewportCameraPose& From, const FViewportCameraPose& To, float Alpha)
{
	FViewportCameraPose Out;
	Out.Location = FMath::Lerp(From.Location, To.Location, Alpha);
	Out.LookAt = FMath::Lerp(From.LookAt, To.LookAt, Alpha);
	Out.Rotation = FQuat::Slerp(From.Rotation.Quaternion(), To.Rotation.Quaternion(), Alpha).Rotator();
	Out.OrthoZoom = FMath::Lerp(From.OrthoZoom, To.OrthoZoom, Alpha);
	return Out;
}

// FViewportCameraController

void FViewportCameraController::FocusOnBox(FEditorViewportClient* Client, const FBox& Box, const TArray<const AActor*>& TargetActors, TOptional<float> PitchOverride)
{
	if (!Client || !Box.IsValid)
		return;

	const UAccessionViewportSettings* Settings = GetDefault<UAccessionViewportSettings>();

	PushHistory(GetIntendedPose(Client));
	bLastActionWasOrbit = false;

	if (Client->IsOrtho())
	{
		// The engine's own framing already handles orthographic zoom correctly, and ortho views see through walls anyway.
		bTransitioning = false;
		Client->FocusViewportOnBox(Box, /*bInstant*/ Settings->bReducedMotion);
		return;
	}

	const FViewportCameraPose Current = GetIntendedPose(Client);
	const FVector Centre = Box.GetCenter();
	const ViewportFraming::FLens Lens = ViewportFraming::GetLens(Client, Settings->FramingPadding);

	// The shape to frame: the corners of each visible part, rather than the one box around everything.
	TArray<FVector> Points;
	ViewportFraming::GatherFramingPoints(Box, TargetActors, Points);

	// Preferred view: approach from the current direction (yaw), so the user keeps their sense of direction.
	// If the camera is inside the item, keep facing the same way.
	const FVector ToTarget = Centre - Current.Location;
	FRotator Preferred = ToTarget.IsNearlyZero(1.0) ? Current.Rotation : ToTarget.Rotation();

	// Pitch stays near a steady eye level instead of following the camera, otherwise a focus that had to raise
	// the camera (to see over something) makes the next one start higher, drifting towards a top-down view.
	// Views of an area (e.g. a chunk) pass their own pitch instead, looking further down to show the layout.
	const double BasePitch = PitchOverride.IsSet()
		? double(PitchOverride.GetValue())
		: FMath::Clamp<double>(Preferred.Pitch,
			Settings->FocusPitch - Settings->FocusPitchTolerance,
			Settings->FocusPitch + Settings->FocusPitchTolerance);

	Preferred.Pitch = FMath::Clamp<double>(BasePitch, -Settings->MaxPitch, Settings->MaxPitch);
	Preferred.Roll = 0.0;

	UWorld* World = Client->GetWorld();

	// Turn only: if, from where the camera already is, facing the item shows all of it, nothing is in the way, and it
	// appears nearly as large as the best framing would make it, don't move. Screen fill covers size and angle at once:
	// a small item nearby, or a wide flat one already seen face-on, just needs a turn; a distant item, or a flat one seen
	// edge-on (a thin sliver), needs the camera to move. Views of an area always reframe.
	if (World && !PitchOverride.IsSet() && Settings->RotateOnlyMinSize < 1.f)
	{
		const FVector ToCentre = Centre - Current.Location;
		const double Distance = ToCentre.Size();

		FRotator Facing = ToCentre.Rotation();
		Facing.Roll = 0.0;

		// The whole item has to be in view from here (no margin needed).
		if (FMath::Abs(Facing.Pitch) <= Settings->MaxPitch &&
			ViewportFraming::IsAllInView(Points, Current.Location, Facing, ViewportFraming::GetLens(Client, 1.0)))
		{
			const double FillHere = ViewportFraming::GetScreenFill(Points, Current.Location, Facing, Lens);
			const double BestFill = ViewportFraming::GetBestFill(Points, Centre, Preferred, Settings->FocusPitch, Settings->MaxPitch, Lens);

			// Fill is an area, so it falls with the square of distance; its square root compares apparent size.
			const double RelativeSize = BestFill > 0.0 ? FMath::Sqrt(FillHere / BestFill) : 0.0;

			if (RelativeSize >= Settings->RotateOnlyMinSize)
			{
				TArray<FVector> Samples;
				ViewportFraming::GetSamplePoints(Box, Samples);

				const ViewportFraming::FLineOfSight LineOfSight(World, Box, TargetActors, Distance + Box.GetExtent().Size());
				if (LineOfSight.CountVisibleSamples(Samples, Current.Location) == Samples.Num())
				{
					FViewportCameraPose Target = Current;
					Target.Rotation = Facing;
					Target.LookAt = Centre;

					UE_LOG(LogAccession, Log, TEXT("ViewportCamera: Turned To Face Item Without Moving (Fills %.0f%% Of Screen, Appears %.0f%% Of Best Size)."),
						FillHere * 100.0, RelativeSize * 100.0);

					TransitionTo(Client, Target);
					return;
				}
			}
		}
	}

	const ViewportFraming::FFraming DirectFraming = ViewportFraming::GetFraming(Points, Centre, Preferred, Lens);
	FViewportCameraPose Target = ViewportFraming::MakePose(Current, DirectFraming.Target, Preferred, DirectFraming.Distance);

	if (World)
	{
		Target = FindClearFraming(World, Box, Points, Preferred, Lens, TargetActors, Target, Current.Location);
	}

	TransitionTo(Client, Target);
}

FViewportCameraPose FViewportCameraController::FindClearFraming(
	UWorld* World,
	const FBox& Box,
	const TArray<FVector>& Points,
	const FRotator& Preferred,
	const ViewportFraming::FLens& Lens,
	const TArray<const AActor*>& TargetActors,
	const FViewportCameraPose& DirectPose,
	const FVector& CurrentLocation) const
{
	using namespace ViewportFraming;

	const UAccessionViewportSettings* Settings = GetDefault<UAccessionViewportSettings>();
	const FVector Centre = Box.GetCenter();

	TArray<FVector> Samples;
	GetSamplePoints(Box, Samples);

	TArray<FCandidateView> Views;
	GetCandidateViews(Preferred, Settings->FocusPitch, Settings->MaxPitch, Views);

	// Frame every view tightly on the shape, and measure how much of the screen the item fills from there.
	double BestDistance = TNumericLimits<double>::Max();
	double BestFill = 0.0;
	double SearchRadius = 0.0;

	for (FCandidateView& View : Views)
	{
		View.Framing = GetFraming(Points, Centre, View.Rotation, Lens);
		View.Pose = MakePose(DirectPose, View.Framing.Target, View.Rotation, View.Framing.Distance);
		View.Fill = GetScreenFill(Points, View.Pose.Location, View.Rotation, Lens);

		BestDistance = FMath::Min(BestDistance, View.Framing.Distance);
		BestFill = FMath::Max(BestFill, View.Fill);
		SearchRadius = FMath::Max(SearchRadius, FVector::Dist(Centre, View.Pose.Location));
	}

	// Rank views, all in degrees of turning: turning away from the current direction, moving the camera,
	// and how much less of the screen the item fills than in the best view. So a long item seen diagonally
	// swings round to side-on, while a compact one keeps roughly the current direction.
	const double FillWeight = FillCostDegrees * Settings->FramingFillPreference;

	for (FCandidateView& View : Views)
	{
		const double FillCost = BestFill > 0.0 ? FillWeight * (1.0 - View.Fill / BestFill) : 0.0;
		const double MoveCost = MoveCostDegrees * FVector::Dist(CurrentLocation, View.Pose.Location) / FMath::Max(BestDistance, 1.0);
		View.Cost = View.TurnCost + FillCost + MoveCost;
	}

	Views.StableSort([](const FCandidateView& A, const FCandidateView& B)
		{ return A.Cost < B.Cost; });

	const FLineOfSight LineOfSight(World, Box, TargetActors, SearchRadius + Box.GetExtent().Size());

	// 1. Best ranked view with a fully clear line of sight.
	int32 BestIndex = INDEX_NONE;
	int32 BestVisible = 0;

	for (int32 i = 0; i < Views.Num(); ++i)
	{
		const int32 Visible = LineOfSight.CountVisibleSamples(Samples, Views[i].Pose.Location);

		if (Visible == Samples.Num())
		{
			UE_LOG(LogAccession, Log, TEXT("ViewportCamera: Framed From Yaw %+.0f, Pitch %+.0f, Item Fills %.0f%% Of Screen (%.0f%% Of Best)%s."),
				FRotator::NormalizeAxis(Views[i].Rotation.Yaw - Preferred.Yaw), Views[i].Rotation.Pitch - Preferred.Pitch,
				Views[i].Fill * 100.0, BestFill > 0.0 ? Views[i].Fill / BestFill * 100.0 : 100.0,
				i > 0 ? TEXT(", Better Views Blocked") : TEXT(""));
			return Views[i].Pose;
		}

		if (Visible > BestVisible)
		{
			BestVisible = Visible;
			BestIndex = i;
		}
	}

	// 2. No fully clear view: accept the best view where the centre and most of the item can be seen.
	if (BestIndex != INDEX_NONE && BestVisible * 2 >= Samples.Num())
	{
		UE_LOG(LogAccession, Log, TEXT("ViewportCamera: No Fully Clear View, Using Best (%d/%d Points Visible)."), BestVisible, Samples.Num());
		return Views[BestIndex].Pose;
	}

	// 3. Enclosed (e.g. an item in a room seen from outside): pull the camera in front of the nearest blocker on the direct line.
	//    The item is then seen, but may be larger than the view.
	const double BlockingDistance = LineOfSight.GetBlockingDistance(DirectPose.Location);
	if (BlockingDistance > 0.0)
	{
		const double PulledDistance = BlockingDistance - OccluderMargin;
		if (PulledDistance > GetNearDistance(Box, Preferred))
		{
			UE_LOG(LogAccession, Log, TEXT("ViewportCamera: Item Enclosed, Camera Pulled In To %.0f From The Item."), PulledDistance);
			return MakePose(DirectPose, Centre, Preferred, PulledDistance);
		}
	}

	UE_LOG(LogAccession, Display, TEXT("ViewportCamera: No Clear View Of Item Found, Using Direct Framing."));
	return DirectPose;
}

void FViewportCameraController::Orbit(FEditorViewportClient* Client, float YawDegrees, float PitchDegrees)
{
	if (!Client)
		return;

	const UAccessionViewportSettings* Settings = GetDefault<UAccessionViewportSettings>();

	const FViewportCameraPose Current = GetIntendedPose(Client);

	if (!bLastActionWasOrbit)
	{
		PushHistory(Current);
	}
	bLastActionWasOrbit = true;

	// Orbit around whatever is centred in view, at the distance of the last look-at point.
	// After a focus this is the focused item; after manual flying it is still what the user is looking at.
	const double PivotDistance = FMath::Max(FVector::Dist(Current.Location, Current.LookAt), 100.0);
	const FVector Pivot = Current.Location + Current.Rotation.Vector() * PivotDistance;

	const FVector Offset = Current.Location - Pivot;
	FRotator OffsetRotation = Offset.Rotation();
	OffsetRotation.Yaw += YawDegrees;
	OffsetRotation.Pitch = FMath::Clamp<double>(OffsetRotation.Pitch + PitchDegrees, -Settings->MaxPitch, Settings->MaxPitch);

	FViewportCameraPose Target = Current;
	Target.Location = Pivot + OffsetRotation.Vector() * Offset.Size();
	Target.Rotation = (Pivot - Target.Location).Rotation();
	Target.Rotation.Roll = 0.0;
	Target.LookAt = Pivot;

	TransitionTo(Client, Target);
}

bool FViewportCameraController::Back(FEditorViewportClient* Client)
{
	if (!Client || History.IsEmpty())
		return false;

	const FViewportCameraPose Previous = History.Pop();
	bLastActionWasOrbit = false;

	TransitionTo(Client, Previous);
	return true;
}

void FViewportCameraController::Tick(FEditorViewportClient* Client, float DeltaTime)
{
	if (!bTransitioning || !Client)
		return;

	// The user moved the camera themselves (mouse, keyboard, another command): let go immediately.
	if (!FViewportCameraPose::Capture(Client).NearlyEquals(LastAppliedPose))
	{
		UE_LOG(LogAccession, Verbose, TEXT("ViewportCamera: Transition Cancelled By External Camera Input."));
		bTransitioning = false;
		return;
	}

	TransitionElapsed += DeltaTime;

	const float Linear = FMath::Clamp(TransitionElapsed / FMath::Max(TransitionDuration, UE_SMALL_NUMBER), 0.f, 1.f);
	const float Eased = FMath::SmoothStep(0.f, 1.f, Linear);

	LastAppliedPose = FViewportCameraPose::Blend(TransitionFrom, TransitionTarget, Eased);
	LastAppliedPose.Apply(Client);

	if (Linear >= 1.f)
	{
		bTransitioning = false;
	}
}

void FViewportCameraController::PushHistory(const FViewportCameraPose& Pose)
{
	if (!History.IsEmpty() && History.Last().NearlyEquals(Pose))
		return;

	History.Add(Pose);

	const int32 MaxHistory = GetDefault<UAccessionViewportSettings>()->MaxHistory;
	if (History.Num() > MaxHistory)
	{
		History.RemoveAt(0, History.Num() - MaxHistory);
	}
}

FViewportCameraPose FViewportCameraController::GetIntendedPose(const FEditorViewportClient* Client) const
{
	return bTransitioning ? TransitionTarget : FViewportCameraPose::Capture(Client);
}

void FViewportCameraController::TransitionTo(FEditorViewportClient* Client, const FViewportCameraPose& Target)
{
	const UAccessionViewportSettings* Settings = GetDefault<UAccessionViewportSettings>();

	if (Settings->bReducedMotion)
	{
		bTransitioning = false;
		Target.Apply(Client);
		return;
	}

	TransitionFrom = FViewportCameraPose::Capture(Client);
	TransitionTarget = Target;
	LastAppliedPose = TransitionFrom;
	TransitionElapsed = 0.f;
	TransitionDuration = Settings->TransitionSeconds;
	bTransitioning = true;
}