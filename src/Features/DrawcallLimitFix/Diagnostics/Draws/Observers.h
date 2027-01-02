#pragma once

// The draws area's observers, subscribed by InstallDraws to the hook points of Events.h.

#include "Features/DrawcallLimitFix/SceneRendererNames.h"
#include "SceneRenderer/Render/Payload/KeptStores.h"
#include "SceneRenderer/Scene/Coordinator/Coordinator.h"

namespace DCLF::Diagnostics
{
	struct MainEpochDone;
	struct CullLatchWritten;
	struct ExtrasSent;
	template <class Store>
	struct StoreUpdated;
	struct GeometryPosted;
	struct MeshRowSent;
	struct MainGraphPasses;
	struct MainVersionsSealed;

	void InstallDraws();

	// The cull counts per frame, every run (CullCounters.cpp).
	void InstallCullCounters();
	// Every build but a release profile (LeaseCheck.cpp).
	void CheckGeometryLeases(const GeometryPosted& a_posted);
	void CheckMeshLease(const MeshRowSent& a_sent);
	// CS_DCLF_PARITY: set parity (SetParity.cpp).
	void GrowSetParityCopies(const MainVersionsSealed& a_sealed);
	void AppendSetParityPass(const MainGraphPasses& a_passes);
	void ReadSetParityCopies(const CullLatchWritten& a_written);
	void CheckSetParity(const MainEpochDone& a_epoch);
	// CS_DCLF_PARITY: kept stores against rebuilds (KeptChecks.cpp).
	void CheckExtras(const ExtrasSent& a_sent);
	void CheckObjectRecords(const StoreUpdated<Draws::ObjectRecordStore>& a_updated);
	void CheckGeometryDraws(const StoreUpdated<Draws::GeometryStore>& a_updated);
	void CheckDrawBound(const StoreUpdated<Draws::DrawBoundStore>& a_updated);
	// CS_DCLF_PARITY: whether every resident slot's shading row was sampled.
	void CheckShadingSampled(const SceneTables& a_tables);
}
