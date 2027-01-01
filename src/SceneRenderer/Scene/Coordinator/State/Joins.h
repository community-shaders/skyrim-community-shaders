#pragma once

#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/Scene/Coordinator/State/Tracked.h"
#include "SceneRenderer/Scene/Model/Records.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"

// The pass's membership passes, the bind queue and its evaluations.

namespace SceneRenderer::Scene
{
	struct CoordinatorJoins
	{
		/** @brief A record the pass binds. */
		struct JoinEntry
		{
			CoordinatorTracked::Tracked* tracked = nullptr;
			AccumulatedPass pass;
			bool layer = false;      // the entry's layer, not its base
			bool rebinding = false;  // a drawn member, which leaves the main phases only once it switches
			bool settled = false;    // bound, or keeps its current binding. The others leave the residents.

			RE::BSGeometry* Geometry() const { return tracked->geometry.get(); }
			std::uint32_t Slot() const { return layer ? tracked->layerSlot : tracked->slot; }
		};
		std::vector<JoinEntry> joins;
		// Settled fades' pipelines asked for ahead of their rebind. The pipeline lane builds a key once, so each is asked for once per table set.
		ankerl::unordered_dense::set<PipelineKey, PipelineKeyHash> settledAsked;
		/** @brief Pure. The merge stores the results in queue order. */
		struct JoinPre
		{
			enum class Kind : std::uint8_t
			{
				Skip,    // not a record to bind, such as a free, shadow only or rejected one
				Kept,    // a member whose binding stands
				Failed,  // no membership pass
				Pass,    // joined by BindObjects
			};
			Kind kind = Kind::Skip;
			RE::BSGeometry* geometry = nullptr;
			bool layer = false;
			MembershipDerived derived;  // the pass's cache entry
			AccumulatedPass pass;
		};
		/** @brief Pure. The merge does the derivation cache's slots. */
		struct JoinResult
		{
			enum class Kind : std::uint8_t
			{
				Skip,      // the mirror's property is not the held one: a swap not applied yet
				Rejected,  // a verdict of this frame leaves it without bindings
				Joined,
			};
			Kind kind = Kind::Skip;
			SceneCapture::LeafView leaf;
			CoordinatorTracked::Tracked::JoinWitness witness;
			bool derivedWitness = false;  // the held derivation's too
			bool classified = false;      // the descriptors and the binding's key and flags are this join's
			Ineligible reason = Ineligible::None;
			LightingDescriptors descriptors;
			CoordinatorTracked::Tracked::JoinBinding binding;
		};
		std::vector<JoinPre> joinPres;
		std::vector<JoinResult> joinResults;
		// Bound by the joins and kept as residents.
		std::vector<std::uint32_t> bindQueue;
		std::uint32_t membershipWitness = ~0u;  // MembershipWitness at the residents' binding
		std::vector<std::uint32_t> bindRetry;   // waited for a material, bound by the next joins
	};
}
