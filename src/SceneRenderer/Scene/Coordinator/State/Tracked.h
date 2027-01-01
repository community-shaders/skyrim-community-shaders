#pragma once

#include "SceneRenderer/Api/ObjectContributors.h"
#include "SceneRenderer/Extensions/ObjectContributors.h"
#include "SceneRenderer/Scene/Coordinator/State/DependentIndex.h"
#include "SceneRenderer/Scene/Model/SceneIdentity.h"
#include "SceneRenderer/Scene/Model/Tables.h"
#include "SceneRenderer/Shading/LightingDescriptors.h"

// Each tracked geometry's entry with its caches and list keys, the scene identity, and the walk's order.

namespace SceneRenderer::Scene
{
	struct CoordinatorTracked
	{
		enum class TrackSource : std::uint8_t
		{
			AttachEvent,
			CategoryAppeared,
		};
		struct Tracked
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			// From the naming event's pins. The scene work's other references are copies of these.
			RE::NiPointer<RE::BSShaderProperty> property, layerProperty;
			RE::BSShaderProperty* HeldProperty(bool a_layer) const { return (a_layer ? layerProperty : property).get(); }
			// Written while the mirror had no record, so evaluated again when a capture names it.
			bool leafWaiting = false;
			std::uint64_t identity = 0;
			std::uint64_t groupIdentity = 0;
			const RE::TESObjectREFR* ownerReference = nullptr;  // the actor that owns it, for lookup only
			const void* ancestorKey = nullptr;                  // AncestorKeyOf, refreshed on structural attachment
			std::uint64_t ancestorMapGeneration = 0;
			std::int32_t ancestorValue = -1;
			RE::NiNode* categoryNode = nullptr;
			Ineligible parentReason = Ineligible::None;

			/** @brief What a join's binding is made from. While it is equal, the binding stands. */
			struct JoinWitness
			{
				std::uint32_t generation = 0;  // of the slot tables
				std::uint32_t geometrySlot = ~0u;
				const RE::BSShaderProperty* property = nullptr;
				const RE::BSShaderMaterial* material = nullptr;  // also the material slot's key
				// A change, such as SetRefraction's kTempRefraction, changes the pass with the same material.
				std::uint64_t flags = 0;
				std::uint32_t alphaState = 0;  // LeafView::AlphaState, 0 for a layer, whose draws apply no alpha property
				std::uint32_t biasWitness = 0;
				std::uint32_t technique = 0;
				std::uint32_t subPass = 0;
				bool interior = false;
				bool alphaBelowOne = false;
				bool fading = false, blendFade = false;

				bool operator==(const JoinWitness&) const = default;
			};
			struct JoinBinding
			{
				std::uint32_t pipelineSlot = ~0u;
				std::uint32_t materialSlot = ~0u;
				std::uint32_t staticFlags = 0;
				std::uint32_t featureBits = 0;  // made with the static flags
				PipelineKey key{};
			};
			/** @brief Slots are checked against their keys before use, so a reused one is never handed back. */
			struct Derived
			{
				bool valid = false;
				JoinWitness witness;
				LightingDescriptors descriptors;
				JoinBinding binding;
			};
			Derived derived;

			/** @brief The cull-only verdict, until a delta walk event retakes it. */
			std::uint32_t candidateFrame = 0;  // PassStamp of the pass that classified it, or 0
			Ineligible candidateReason = Ineligible::None;
			Api::EntryClass entryClass = Api::EntryClass::None;
			bool entryClassResolved = false;
			// Its component's next event rewrites it, and it is not drawn meanwhile.
			bool streamWaiting = false;
			bool streamRefused = false;
			RE::NiPointer<RE::NiNode> sourceRef;
			// Fade-root owners are copies of it.
			RE::NiPointer<RE::NiAVObject> fadeNodeRef;
			std::uint8_t veto = 0;
			// Separate from entryClass, since a face shape is both.
			bool actorOwned = false;
			bool ownerResolved = false;
			Ineligible accumulateReason = Ineligible::None;
			std::uint32_t slot = kNoObjectSlot;  // its object record's, kNoObjectSlot without one
			// The node whose bound decides sun caster candidacy, fixed while the geometry is tracked. listedRoot is cleared on unlisting.
			const RE::NiAVObject* entryRoot = nullptr;
			std::uint32_t layerSlot = kNoObjectSlot;
			Derived layerDerived;
			MembershipDerived membershipDerived, membershipLayerDerived;
			// MoverTrait bits: why it moves with no event to say so, or 0. Set by a classifying evaluation and kept.
			std::uint32_t moverTraits = 0;
			// The innermost reference on its chain, or its category node without one.
			const void* moveKey = nullptr;
			// The nodes whose hidden stores name it. Listed while the epoch is the index's.
			std::vector<const RE::NiAVObject*> hiddenChain;
			std::uint32_t hiddenChainEpoch = 0;
			/** @brief What its evaluation read. */
			enum PropertyListing : std::uint8_t
			{
				kListedProperty,
				kListedAlpha,
				kListedEmittance,  // external emittance's shared colour
				kListedFadeNode,   // the property's, for a fade that starts or ends
				kListedLayerProperty,
				kPropertyListings
			};
			std::array<DependentIndex::Listing, kPropertyListings> propertyListings;
			const RE::NiAVObject* listedRoot = nullptr;
			std::uint8_t bucket = kNoBucket;
			std::uint32_t scheduledWalk = 0;
			static constexpr std::uint8_t kNoBucket = 0xFF;
		};
		ankerl::unordered_dense::map<RE::BSGeometry*, Tracked> tracked;
		SceneIdentity sceneIdentity;
		std::vector<Tracked*> order;  // the entries of the walk, by round
	};
}
