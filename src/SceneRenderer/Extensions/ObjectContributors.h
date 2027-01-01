#pragma once

// Core's side of Api/ObjectContributors.h: the registered contributions and the Lighting join rules, which eligibility, the walk, captures
// and classification read as data.

#include "SceneRenderer/Api/FrameValues.h"
#include "SceneRenderer/Api/ObjectContributors.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"
#include "SceneRenderer/Extensions/ClassifyInputs.h"
#include "SceneRenderer/Settings/Toggles.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace RE
{
	class BSFadeNode;
	class BSShaderProperty;
	class NiNode;
	class TESObjectREFR;
}

namespace SceneRenderer::Api
{
	// What a Lighting join rule reads of an object. Built per join and per derive.
	class LightingJoinView
	{
	public:
		const SceneCapture::PropertyRecord& property;
		const SceneCapture::LeafView& leaf;
		std::uint32_t referenceFacts = 0;  // each ReferenceFactId's bits
		std::uint16_t contributorBits = 0;

		std::uint64_t PropertyFlags() const { return property.flags; }  // BSShaderProperty::EShaderPropertyFlag bits
		bool Fact(ReferenceFactId a_fact) const { return a_fact.index < 32 && ((referenceFacts >> a_fact.index) & 1u); }
		std::uint32_t FactValue(ReferenceFactId a_fact) const
		{
			return a_fact.index < 32 ? (referenceFacts >> a_fact.index) & ((1u << a_fact.width) - 1u) : 0u;
		}
		// A declared geometry extra's value, or GeometryRecord::kNoExtra or kWrongExtra.
		std::int64_t Extra(GeometryExtraId a_extra) const
		{
			return leaf.geometry && a_extra.index < leaf.geometry->extraValues.size() ? leaf.geometry->extraValues[a_extra.index] : SceneCapture::GeometryRecord::kNoExtra;
		}
		bool Skinned() const { return leaf.Skinned(); }
	};
}

namespace SceneRenderer::Extensions
{
	inline constexpr std::uint32_t kTechniqueSlots = 32;
	// For the features' contributions. Grow it before registering more.
	inline constexpr std::uint32_t kFrameGlobalsFloats = 64;

	struct TechniqueEntry  // by technique
	{
		bool taken = false;
		std::uint32_t objectFlags = 0;
		Api::ObjectExtras extras = Api::ObjectExtras::None;
	};
	using TechniqueEntries = std::array<TechniqueEntry, kTechniqueSlots>;

	const TechniqueEntries& RegisteredTechniques();

	inline std::uint32_t TechniqueObjectFlags(const TechniqueEntries& a_techniques, std::uint32_t a_technique)
	{
		return a_technique < a_techniques.size() ? a_techniques[a_technique].objectFlags : 0u;
	}

	inline bool TechniqueOn(const TechniqueEntries& a_techniques, std::uint32_t a_technique)
	{
		return a_technique < a_techniques.size() && a_techniques[a_technique].taken;
	}

	// Core's extras rows a_technique's objects take.
	inline Api::ObjectExtras TechniqueExtras(std::uint32_t a_technique)
	{
		const auto& techniques = RegisteredTechniques();
		return a_technique < techniques.size() ? techniques[a_technique].extras : Api::ObjectExtras::None;
	}

	inline constexpr std::uint32_t kGeometryTypeSlots = 16;
	using GeometryTypeContributions = std::array<Api::GeometryTypeContribution, kGeometryTypeSlots>;
	const GeometryTypeContributions& RegisteredGeometryTypeContributions();

	// Empty past the slots.
	inline const Api::GeometryTypeContribution& GeometryTypeContributionOf(std::uint8_t a_type)
	{
		static constexpr Api::GeometryTypeContribution kNone{};
		const auto& types = RegisteredGeometryTypeContributions();
		return a_type < types.size() ? types[a_type] : kNone;
	}

	inline bool GeometryTypeMoves(std::uint8_t a_type)
	{
		return GeometryTypeContributionOf(a_type).moves;
	}

	// Null when a_type's objects draw whole.
	inline auto GeometryRangesOf(std::uint8_t a_type)
	{
		return GeometryTypeContributionOf(a_type).ranges;
	}

	inline bool GeometryTypeRanged(std::uint8_t a_type)
	{
		return GeometryRangesOf(a_type) != nullptr;
	}

	// For a_type's skinless objects.
	inline Api::FrameValueItemClass GeometryItemClassOn(std::uint8_t a_type)
	{
		return GeometryTypeContributionOf(a_type).itemClass;
	}

	// The item class the coordinator plans a record as, which the frame values parity tests too. Only a skinless geometry with a palette
	// block gets its contribution's class.
	inline Api::FrameValueItemClass PlannedItemClass(bool a_paletteBlock, std::uint8_t a_type, bool a_skinned)
	{
		return a_paletteBlock && !a_skinned ? GeometryTypeContributionOf(a_type).itemClass : Api::FrameValueItemClass::None;
	}

	using EntryClassRules = std::array<Api::GeometryTypeContribution::EntryRule, static_cast<std::size_t>(Api::EntryClass::Count)>;
	const EntryClassRules& RegisteredEntryClassRules();

	// For a geometry of a_type under a parent of mirrored kind a_parentKind.
	inline Api::EntryClass EntryClassOf(std::uint8_t a_type, std::uint32_t a_parentKind)
	{
		const auto& entry = GeometryTypeContributionOf(a_type).entry;
		return (entry.parentKind & a_parentKind) ? entry.entryClass : Api::EntryClass::None;
	}

	inline const Api::GeometryTypeContribution::EntryRule& EntryClassRuleOf(Api::EntryClass a_class)
	{
		return RegisteredEntryClassRules()[a_class < Api::EntryClass::Count ? static_cast<std::size_t>(a_class) : 0];
	}

	/**
	 * @brief Whether a mirrored node's reference is an actor. Equipment is shown, hidden and swapped with no event, and a skeleton moves with
	 * nothing on its chain to say so, so an actor's entries are checked and placed every frame.
	 */
	inline bool ActorOwned(const SceneCapture::NodeRecord& a_record)
	{
		return a_record.userData && a_record.formType == static_cast<std::uint8_t>(RE::FormType::ActorCharacter);
	}

	// By CategoryRootId.
	std::span<const Api::CategoryRootsContribution> RegisteredCategoryRoots();
	// A null gather means none.
	const Api::UnheldRootsContribution& RegisteredUnheldRoots();
	// The family whose geometry claim takes a_facts, or empty.
	std::string_view ClaimedBy(const Api::GeometryClaimFacts& a_facts);

	// Game thread, in the game half. a_out comes zeroed.
	void CaptureFrameGlobals(std::array<float, kFrameGlobalsFloats>& a_out);

	// ---- The Lighting join rules.

	// Grow these before registering more. Facts share the node record's 32 bits, and property bits the property record's 16.
	inline constexpr std::size_t kReferenceFactSlots = 4;
	inline constexpr std::size_t kPropertyBitsSlots = 4;
	inline constexpr std::size_t kFeatureObjectBitSlots = 9;
	// Pass descriptor bits 3-8, the light counts, which the engine's GetPixelTechnique drops.
	inline constexpr std::uint32_t kLightingPixelSplitBits = 0x1f8u;
	inline constexpr std::uint32_t kLightingKeySpareBits = 3;

	struct ReferenceFactEntry : Api::ReferenceFact
	{
		std::uint32_t first = 0;  // its first bit
	};
	struct LightingJoinRules
	{
		std::array<ReferenceFactEntry, kReferenceFactSlots> facts{};  // by ReferenceFactId::index
		std::uint32_t factCount = 0;
		std::uint32_t factBits = 0;                                                   // node record fact bits taken
		std::uint32_t factsNone = 0;                                                  // each fact's none value in its bits
		std::array<std::string, SceneCapture::kGeometryExtraSlots> geometryExtras{};  // by GeometryExtraId::index
		std::uint32_t geometryExtraCount = 0;
		std::array<Api::PropertyBits, kPropertyBitsSlots> propertyBits{};
		std::uint32_t propertyBitsCount = 0;
		std::uint16_t propertyBitsTaken = 0;
		std::array<Api::FeatureObjectBit, kFeatureObjectBitSlots> featureBits{};
		std::uint32_t featureBitCount = 0;
		std::uint32_t featureBitsTaken = 0;
		std::uint32_t sunCasterExclusions = 0;  // the feature bits that exclude sun casters
		std::uint32_t emissiveScaleBit = 0;     // the feature bit with an emissiveScale, or 0
		decltype(Api::FeatureObjectBit::emissiveScale) emissiveScale = nullptr;
	};
	const LightingJoinRules& RegisteredLightingJoinRules();

	// On the capturing thread. A null reference, or one whose forms were freed, gives each fact's none value.
	std::uint32_t ReferenceFactsOf(const RE::TESObjectREFR* a_reference);
	inline std::uint32_t ReferenceFactsNone() { return RegisteredLightingJoinRules().factsNone; }
	inline std::span<const std::string> GeometryExtraNames()
	{
		const auto& rules = RegisteredLightingJoinRules();
		return { rules.geometryExtras.data(), rules.geometryExtraCount };
	}
	// a_material is the property's, held by the caller, or null when there is none to read.
	std::uint16_t CapturePropertyBits(const RE::BSShaderProperty& a_property, const RE::BSShaderMaterial* a_material, bool a_port);
	// Per join.
	std::uint32_t FeatureObjectBitsOf(const Api::LightingJoinView& a_view, bool a_port);
	// The record flags paired with a_featureBits (Api::FeatureObjectBit::recordFlag).
	inline std::uint32_t FeatureRecordFlagsOf(std::uint32_t a_featureBits)
	{
		const auto& rules = RegisteredLightingJoinRules();
		std::uint32_t flags = 0;
		for (std::uint32_t i = 0; i < rules.featureBitCount; ++i)
			flags |= (a_featureBits & rules.featureBits[i].bit) ? rules.featureBits[i].recordFlag : 0u;
		return flags;
	}
	// The feature object bit whose objects' emissive colour is scaled, and its scale now. No bit without a registration.
	struct EmissiveScale
	{
		std::uint32_t bit = 0;
		float scale = 1.0f;

		float Of(std::uint32_t a_featureBits) const { return (a_featureBits & bit) ? scale : 1.0f; }
	};
	EmissiveScale CurrentEmissiveScale(bool a_interior);
	// How the shadow views (the sun's and the local lights', not the occlusion maps) cull their casters' back faces this frame.
	struct CasterCulling
	{
		// The views' unculled pipelines are kept ready, so `unculled` can change without a caster missing.
		bool ready = false;
		// Casters draw without culling, except those with kShadowKeepsCulling. Only with `ready`.
		bool unculled = false;
	};
	// What a view block carries when its view has no clip texture this frame.
	inline constexpr std::uint32_t kNoCasterClipTexture = ~0u;
	struct CasterClipTexture
	{
		std::uint32_t index = kNoCasterClipTexture;  // in the heap
		float scale = 1.0f;                          // texels per pixel of the view
	};
	// What Interior Sun changes in how the shadow views draw their casters.
	struct SunCasterRules
	{
		// Written at install, for any thread after it.

		// Asked once a frame, before the shadow views are captured. Null keeps the engine's culling.
		CasterCulling (*culling)() = nullptr;
		// Whether the sun lights the interior the frame shows. Asked once a frame on the game thread, while the globals are captured.
		bool (*sunlitInterior)() = nullptr;
		// The published ids of the clip textures. The shadow draws declare reads of them in every graph, so the graph orders their writes first.
		std::span<const std::string_view> clipIds;

		// The render thread's, written in a shadow commit's hooks.

		// The sun cascades draw their casters with window-clip pipelines: a view's clip texture discards what lies sunward of a window pane.
		// Taken at the next frame's shadow capture.
		bool windowClip = false;
		// The clip textures the sun needs this cell are not made yet. The load hold waits on it.
		bool mapsPending = false;
		// The rest is one commit's: each starts with none.
		std::uint32_t excludedCasters = 0;                                      // the feature bits the sun views drop casters by, for BuildDrawsLatch::viewExcludedFeatureBits
		std::vector<std::pair<std::uint32_t, CasterClipTexture>> clipTextures;  // by shadow slot

		void BeginCommit()
		{
			excludedCasters = 0;
			clipTextures.clear();
		}
		CasterClipTexture ClipOf(std::uint32_t a_slot) const
		{
			const auto found = std::ranges::find(clipTextures, a_slot, &std::pair<std::uint32_t, CasterClipTexture>::first);
			return found != clipTextures.end() ? found->second : CasterClipTexture{};
		}
	};
	SunCasterRules& SunCasters();
	// The feature bits a sun view can drop its casters by. Any thread.
	inline std::uint32_t SunCasterExclusionBits() { return RegisteredLightingJoinRules().sunCasterExclusions; }
	// The pixel split bits PixelDescriptorFromPass clears.
	inline std::uint32_t LightingPixelDropped() { return kLightingPixelSplitBits & ~Api::LightingPassRule().pixelKeep; }
	inline std::uint32_t LightingRawTechnique(std::uint32_t a_raw)
	{
		const auto& rule = Api::LightingPassRule();
		if (a_raw & rule.rawWhen) {
			a_raw |= rule.rawSet;
			a_raw ^= rule.rawFlip;
		}
		return a_raw;
	}
}
