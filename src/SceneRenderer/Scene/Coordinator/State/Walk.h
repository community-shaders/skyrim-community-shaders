#pragma once

// The frame state both halves read, and the evaluation rounds' results.

#include "SceneRenderer/Extensions/ClassifyInputs.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Scene/Coordinator/State/Mirror.h"
#include "SceneRenderer/Scene/Coordinator/State/Tracked.h"
#include "SceneRenderer/Shading/FrameGlobals.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"
#include "Snapshot/Holders.h"

namespace SceneRenderer::Scene
{
	struct CoordinatorWalk
	{
		// Read once by the walk, so the joins agree with it.
		bool sceneBuilt = false;  // the walk ran
		bool frameInterior = false;
		std::array<std::uint32_t, 4> frameDecalBias{};
		/** @brief Bindings that may hold a decal bias mode. A view's forward decals carry only the forward flag. */
		static constexpr std::uint32_t kDecalBindings = kObjectDecal | kObjectForward;
		/** @brief frameDecalBias in one value. */
		std::uint32_t DecalBiasWitness() const { return frameDecalBias[1] | (frameDecalBias[2] << 8) | (frameDecalBias[3] << 16); }
		enum MoverTrait : std::uint32_t
		{
			kTraitEntryClass = 1u << 0,  // a per-frame entry class's, such as a face shape
			kTraitActor = 1u << 1,       // an actor's (Extensions::ActorOwned)
			kTraitSkin = 1u << 2,
			kTraitMoves = 1u << 3,      // a controller or non-fixed rigid body on its chain, or a geometry type contribution's mover
			kTraitRootMoves = 1u << 4,  // RootMoves
		};
		static constexpr std::size_t kFanoutGrain = 64;
		static constexpr std::size_t kFanoutMinEntries = 128;
		/** @brief RootMovesNow's answers within one chunk of an evaluation round, or a whole round off the pool. */
		using RootMotion = ankerl::unordered_dense::map<const RE::NiAVObject*, bool>;
		struct TrackedDelta
		{
			bool entryClassSet = false;
			Api::EntryClass entryClass = Api::EntryClass::None;
			bool ownerSet = false;
			bool actorOwned = false;
			bool candidateSet = false;  // classified, or its frame verdict changed
			std::uint32_t candidateFrame = 0;
			Ineligible candidateReason = Ineligible::None;
		};
		/** @brief Made from the frozen mirror, the entry's own Tracked and the pass snapshot alone. */
		struct EvalResult
		{
			enum class Write : std::uint8_t
			{
				None,
				NoLeaf,
				Rejected,
				Record,
			};
			Write write = Write::None;
			TrackedDelta delta;
			SceneCapture::LeafView leaf;
			Ineligible reason = Ineligible::None;
			bool shadowOnly = false;
			bool focusOnly = false;   // a hidden actor part that only focus views draw (kObjectFocusOnly)
			bool entryTaken = false;  // a taken entry class's, which the merge resolves (ComponentsResolve)
			std::uint16_t drawnRanges = 0;
			bool lodChain = false;
			bool mapHidden = false;         // kObjectMapHidden
			std::uint32_t paletteRows = 0;  // of the bones, if they fit, or of a particle member's block
			bool caster = false;
			std::uint32_t shadowTechnique = 0;
			const RE::BSShaderMaterial* shadowMaterial = nullptr;  // for the alpha-tested techniques' diffuse
			ID3D11ShaderResourceView* shadowDiffuse = nullptr;
			std::array<std::uint32_t, kOcclusionViews> occlusion{};
			bool classified = false;
			std::uint32_t traits = 0;
			bool mayRecord = false;
			const RE::NiAVObject* rootCandidate = nullptr;
			bool rootMovesNow = false;
			const void* moveKey = nullptr;
		};
		/** @brief What a pass's evaluations read in place of the live ones. */
		Extensions::ClassifyInputSet passClassifyInputs;
		std::shared_ptr<const FrameGlobals> passGlobals;
		std::vector<EvalResult> evalResults;
		bool fullEvaluation = true;  // after a reset, a load or a live toggle
		std::uint32_t walkSerial = 0;
		std::uint64_t trackedLayout = 0;  // moves when an entry joins or leaves the tracked set
		std::vector<RE::BSGeometry*> pendingEvaluation;
		std::uint64_t pluginFirstWrites = 0;  // PluginGeometry::FirstWrites at the last walk
		std::array<std::uint32_t, static_cast<std::size_t>(Ineligible::Count)> buckets{};
	};
}
