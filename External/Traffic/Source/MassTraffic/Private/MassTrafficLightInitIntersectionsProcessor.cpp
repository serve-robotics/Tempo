// Copyright Epic Games, Inc. All Rights Reserved.

#include "MassTrafficLightInitIntersectionsProcessor.h"
#include "MassTrafficFragments.h"
#include "MassTrafficControllerRegistrySubsystem.h" // [SERVE-PATCH P17]
#include "MassTrafficDelegates.h"
#include "MassTrafficFieldOperations.h"
#include "MassCrowdSubsystem.h"
#include "MassExecutionContext.h"


UMassTrafficLightInitIntersectionsProcessor::UMassTrafficLightInitIntersectionsProcessor()
	: EntityQuery(*this)
{
	bAutoRegisterWithProcessingPhases = false;
}

void UMassTrafficLightInitIntersectionsProcessor::ConfigureQueries(const TSharedRef<FMassEntityManager>& EntityManager)
{
	EntityQuery.AddRequirement<FMassTrafficLightIntersectionFragment>(EMassFragmentAccess::ReadWrite);
	EntityQuery.AddRequirement<FTransformFragment>(EMassFragmentAccess::ReadWrite);
	EntityQuery.AddSubsystemRequirement<UMassCrowdSubsystem>(EMassFragmentAccess::ReadWrite);
	EntityQuery.AddSubsystemRequirement<UMassTrafficSubsystem>(EMassFragmentAccess::ReadWrite);

	ProcessorRequirements.AddSubsystemRequirement<UMassTrafficSubsystem>(EMassFragmentAccess::ReadWrite);
}

void UMassTrafficLightInitIntersectionsProcessor::Execute(FMassEntityManager& EntityManager, FMassExecutionContext& Context)
{
	// Cast AuxData to required FMassTrafficLightIntersectionSpawnData
	FInstancedStruct& AuxInput = Context.GetMutableAuxData();
	if (!ensure(AuxInput.GetPtr<FMassTrafficLightIntersectionSpawnData>()))
	{
		return;
	}
	FMassTrafficLightIntersectionSpawnData& TrafficLightIntersectionsSpawnData = AuxInput.GetMutable<FMassTrafficLightIntersectionSpawnData>();
	const UMassTrafficControllerRegistrySubsystem& TrafficControllerRegistry = *EntityManager.GetWorld()->GetSubsystem<UMassTrafficControllerRegistrySubsystem>(); // [SERVE-PATCH P17]
	
	// Process chunks
	int32 Offset = 0;
	EntityQuery.ForEachEntityChunk(Context, [&](FMassExecutionContext& QueryContext)
	{
		// Get Mass crowd subsystem.
		UMassCrowdSubsystem* MassCrowdSubsystem = QueryContext.GetMutableSubsystem<UMassCrowdSubsystem>();
		UMassTrafficSubsystem* MassTrafficSubsystem = QueryContext.GetMutableSubsystem<UMassTrafficSubsystem>();

		const int32 NumEntities = QueryContext.GetNumEntities();
		const TArrayView<FMassTrafficLightIntersectionFragment> TrafficLightIntersectionFragments = QueryContext.GetMutableFragmentView<FMassTrafficLightIntersectionFragment>();
		const TArrayView<FTransformFragment> TransformFragments = QueryContext.GetMutableFragmentView<FTransformFragment>();

		// Swap in pre-initialized fragments
		// Note: We do a Memswap here instead of a Memcpy as Memcpy would copy the internal TArray 
		// data pointers from the AuxInput TArrays which will be freed at the end of spawn
		FMemory::Memswap(TrafficLightIntersectionFragments.GetData(), &TrafficLightIntersectionsSpawnData.TrafficLightIntersectionFragments[Offset], sizeof(FMassTrafficLightIntersectionFragment) * NumEntities);

		// Swap in transforms
		check(sizeof(FTransformFragment) == sizeof(FTransform));
		FMemory::Memswap(TransformFragments.GetData(), &TrafficLightIntersectionsSpawnData.TrafficLightIntersectionTransforms[Offset], sizeof(FTransformFragment) * NumEntities);

		// Init intersection lane states -
		for (int32 EntityIndex = 0; EntityIndex < NumEntities; ++EntityIndex)
		{
			const FMassEntityHandle IntersectionEntityHandle = QueryContext.GetEntity(EntityIndex);
			
			FMassTrafficLightIntersectionFragment& TrafficIntersectionFragment = TrafficLightIntersectionFragments[EntityIndex];

			// [SERVE-PATCH P17] A side keeps only its nearest light (MassTrafficIntersections.cpp). Add every other light
			// registered for the same side as a twin with the same control in each period, so it shows the same state.
			const TArray<FMassTrafficLightInstanceDesc>& Descs = TrafficControllerRegistry.GetTrafficLightInstanceDescs();
			for (int32 L = TrafficIntersectionFragment.TrafficLights.Num() - 1; L >= 0; --L)
			{
				const FMassTrafficLight Light = TrafficIntersectionFragment.TrafficLights[L];
				const FMassTrafficLightInstanceDesc* Own = Descs.FindByPredicate([&Light](const FMassTrafficLightInstanceDesc& D) { return D.Position == Light.Position && D.ZRotation == Light.ZRotation; });
				for (const FMassTrafficLightInstanceDesc& D : Descs)
				{
					if (Own == nullptr || &D == Own || !D.ControlledIntersectionSideMidpoint.Equals(Own->ControlledIntersectionSideMidpoint, 1.0))
					{
						continue;
					}
					FMassTrafficLight Twin = Light;
					Twin.Position = D.Position;
					Twin.ZRotation = D.ZRotation;
					const int32 T = TrafficIntersectionFragment.TrafficLights.Add(Twin);
					for (FMassTrafficPeriod& Period : TrafficIntersectionFragment.Periods)
					{
						if (Period.TrafficLightControls.IsValidIndex(L))
						{
							Period.TrafficLightControls.SetNum(T + 1);
							Period.TrafficLightControls[T] = Period.TrafficLightControls[L];
						}
					}
				}
			}

			// Tell each of the traffic light controlled lanes which FMassTrafficLightIntersectionFragment is associated with it.
			for (FMassTrafficPeriod& Period : TrafficIntersectionFragment.Periods)
			{
				for (FZoneGraphTrafficLaneData* TrafficLaneData : Period.VehicleLanes)
				{
					TrafficLaneData->IntersectionEntityHandle = IntersectionEntityHandle;
				}
			}

			// Close all vehicle and pedestrian lanes, and stop all traffic lights, controlled by this intersection.
			// The 'update intersection processor' will take it from here.
			TrafficIntersectionFragment.RestartIntersection(MassCrowdSubsystem);

			// TODO:  In the future, UMassTrafficSubsystem::RegisterTrafficIntersectionEntity and related code should be refactored.
			// UMassTrafficIntersectionSpawnDataGenerator generates intersection spawn data for intersections in all ZoneGraphStorages,
			// but UMassTrafficSubsystem::RegisterTrafficIntersectionEntity takes a ZoneIndex,
			// which is only unique within a single ZoneGraphStorage.
			//
			// This issue is pre-existing and currently outside the scope of this "traffic light / traffic sign intersection" refactor.
			// It also doesn't look like its used outside of the "Mass Traffic Field Operation" code.

			// Cache intersection entities in the traffic coordinator
			MassTrafficSubsystem->RegisterTrafficIntersectionEntity(TrafficIntersectionFragment.ZoneIndex, QueryContext.GetEntity(EntityIndex));
		}

		Offset += NumEntities;
	});

	UMassTrafficSubsystem& MassTrafficSubsystem = Context.GetMutableSubsystemChecked<UMassTrafficSubsystem>();
	// Broadcast intersections initialized
	UE::MassTrafficDelegates::OnPostInitTrafficIntersections.Broadcast(&MassTrafficSubsystem);
	MassTrafficSubsystem.PerformFieldOperation(UMassTrafficRetimeIntersectionPeriodsFieldOperation::StaticClass());
}
