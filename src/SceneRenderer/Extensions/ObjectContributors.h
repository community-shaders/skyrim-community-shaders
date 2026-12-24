#pragma once

// Core's side of the object contributor contracts in Api/ObjectContributors.h.
// Registered contributions are stored here and read as data by eligibility, the walk, captures and classification.
// Also holds the Lighting join rules and the calls captures, joins and derives make into them.

#include "SceneRenderer/Api/FrameValues.h"
#include "SceneRenderer/Api/ObjectContributors.h"
#include "SceneRenderer/Extensions/ClassifyInputs.h"
#include "SceneRenderer/Settings/Toggles.h"
#include "SceneRenderer/EngineAccess/Capture/SceneCapture.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace RE
{
	class BSFadeNode;
	class BSShaderProperty;
	class NiNode;
	class TESObjectREFR;
}

namespace SceneRenderer::Api
{
	/**
	 * @brief What a shading contribution's derive gets: the sampled property, its fade node, and the zero-filled feature block to write.
	 * Read the fade node from fadeNode, never from property.fadeNode: the property's pointer can name a freed node.
	 */
	class ShadingDerivation
	{
	public:
		const RE::BSShaderProperty& property;
		const RE::BSFadeNode* fadeNode;  // the property's fade node while it is alive (Lifetime::FadeNodeOf), or null
		std::span<float, kShadingBlockWords> block;
	};

	/** @brief What a Lighting join rule reads of an object. Built per join and per derive. Read-only. */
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
		/** @brief A declared geometry extra's value, or GeometryRecord::kNoExtra or kWrongExtra. */
		std::int64_t Extra(GeometryExtraId a_extra) const
		{
			return leaf.geometry && a_extra.index < leaf.geometry->extraValues.size() ? leaf.geometry->extraValues[a_extra.index] : SceneCapture::GeometryRecord::kNoExtra;
		}
		bool Skinned() const { return leaf.Skinned(); }
	};
}

namespace SceneRenderer::Extensions
{
	/** @brief Number of Lighting technique slots a contribution may name. */
	inline constexpr std::uint32_t kTechniqueSlots = 32;
	/** @brief Floats FrameGlobals holds for the features' contributions. Grow it before registering more. */
	inline constexpr std::uint32_t kFrameGlobalsFloats = 64;

	/** @brief A technique's contribution. */
	struct TechniqueEntry
	{
		bool taken = false;
		std::uint32_t objectFlags = 0;
		Api::ObjectExtras extras = Api::ObjectExtras::None;
	};
	using TechniqueEntries = std::array<TechniqueEntry, kTechniqueSlots>;

	/** @brief Any thread, after InstallFeatures. The technique contributions by technique. */
	const TechniqueEntries& RegisteredTechniques();

	/** @brief The record flags a_technique's objects carry, or 0. */
	inline std::uint32_t TechniqueObjectFlags(const TechniqueEntries& a_techniques, std::uint32_t a_technique)
	{
		return a_technique < a_techniques.size() ? a_techniques[a_technique].objectFlags : 0u;
	}

	/** @brief Whether a_technique's objects are DCLF's: a feature took the technique. */
	inline bool TechniqueOn(const TechniqueEntries& a_techniques, std::uint32_t a_technique)
	{
		return a_technique < a_techniques.size() && a_techniques[a_technique].taken;
	}

	/** @brief Core's extras rows a_technique's objects take. */
	inline Api::ObjectExtras TechniqueExtras(std::uint32_t a_technique)
	{
		const auto& techniques = RegisteredTechniques();
		return a_technique < techniques.size() ? techniques[a_technique].extras : Api::ObjectExtras::None;
	}

	/** @brief Number of geometry type slots a contribution may name. */
	inline constexpr std::uint32_t kGeometryTypeSlots = 16;
	using GeometryTypesPorted = std::array<bool, kGeometryTypeSlots>;
	/** @brief Any thread, after InstallFeatures. */
	const GeometryTypesPorted& RegisteredGeometryTypes();

	/** @brief Whether a_type's objects are DCLF's. */
	inline bool GeometryTypeOn(std::uint8_t a_type)
	{
		const auto& types = RegisteredGeometryTypes();
		return a_type < types.size() && types[a_type];
	}

	using GeometryTypeContributions = std::array<Api::GeometryTypeContribution, kGeometryTypeSlots>;
	/** @brief Any thread, after InstallFeatures. */
	const GeometryTypeContributions& RegisteredGeometryTypeContributions();

	/** @brief a_type's contribution, or an empty one past the slots. */
	inline const Api::GeometryTypeContribution& GeometryTypeContributionOf(std::uint8_t a_type)
	{
		static constexpr Api::GeometryTypeContribution kNone{};
		const auto& types = RegisteredGeometryTypeContributions();
		return a_type < types.size() ? types[a_type] : kNone;
	}

	/** @brief Whether a_type's objects are movers. */
	inline bool GeometryTypeMoves(std::uint8_t a_type)
	{
		const auto& type = GeometryTypeContributionOf(a_type);
		return type.moves && type.ported;
	}

	/** @brief a_type's range capture, or null when its objects draw whole. */
	inline auto GeometryRangesOf(std::uint8_t a_type)
	{
		return GeometryTypeContributionOf(a_type).ranges;
	}

	/** @brief Whether a_type's objects draw captured ranges. */
	inline bool GeometryTypeRanged(std::uint8_t a_type)
	{
		return GeometryRangesOf(a_type) != nullptr;
	}

	/** @brief The item class a_type's skinless objects get. */
	inline Api::FrameValueItemClass GeometryItemClassOn(std::uint8_t a_type)
	{
		const auto& type = GeometryTypeContributionOf(a_type);
		return type.ported ? type.itemClass : Api::FrameValueItemClass::None;
	}

	/**
	 * @brief The item class the coordinator plans a record as. The frame values parity tests the same rule.
	 * Only a skinless geometry with a palette block gets its contribution's class. Everything else is None.
	 */
	inline Api::FrameValueItemClass PlannedItemClass(bool a_paletteBlock, std::uint8_t a_type, bool a_skinned)
	{
		return a_paletteBlock && !a_skinned ? GeometryTypeContributionOf(a_type).itemClass : Api::FrameValueItemClass::None;
	}

	using EntryClassRules = std::array<Api::GeometryTypeContribution::EntryRule, static_cast<std::size_t>(Api::EntryClass::Count)>;
	/** @brief Any thread, after InstallFeatures. */
	const EntryClassRules& RegisteredEntryClassRules();

	/** @brief The entry class of a geometry of a_type under a parent of mirrored kind a_parentKind. */
	inline Api::EntryClass EntryClassOf(std::uint8_t a_type, std::uint32_t a_parentKind)
	{
		const auto& entry = GeometryTypeContributionOf(a_type).entry;
		return (entry.parentKind & a_parentKind) ? entry.entryClass : Api::EntryClass::None;
	}

	inline const Api::GeometryTypeContribution::EntryRule& EntryClassRuleOf(Api::EntryClass a_class)
	{
		return RegisteredEntryClassRules()[a_class < Api::EntryClass::Count ? static_cast<std::size_t>(a_class) : 0];
	}

	/** @brief An owner class as the walk keeps it. Tracked entries hold a copy, resolved once. */
	struct OwnerClassRule
	{
		Api::EntryClass ownerClass = Api::EntryClass::None;
		bool everyFrame = false;
		bool ownMotion = false;
		bool published = false;
	};
	/** @brief Owner classes indexed by RE::FormType. */
	using OwnerClasses = std::array<OwnerClassRule, 256>;
	/** @brief Any thread, after InstallFeatures. */
	const OwnerClasses& RegisteredOwnerClasses();

	inline const OwnerClassRule& OwnerClassOfForm(std::uint8_t a_formType)
	{
		return RegisteredOwnerClasses()[a_formType];
	}

	/** @brief The owner class of a mirrored node's reference. */
	inline const OwnerClassRule& OwnerClassOf(const SceneCapture::NodeRecord& a_record)
	{
		static constexpr OwnerClassRule kNone{};
		return a_record.userData ? OwnerClassOfForm(a_record.formType) : kNone;
	}

	/** @brief The timing report's label for owner class entries. "owned" while none is registered. */
	std::string_view OwnedEntriesLabel(bool a_withoutRecord);

	/** @brief Objects whose property has any of propertyFlags are DCLF's only while the geometry type matches. */
	struct PropertyFlagRule
	{
		std::uint64_t propertyFlags = 0;
		std::uint8_t geometryType = 0xFF;
	};
	/** @brief Any thread, after InstallFeatures. Techniques that share a rule list it once. */
	std::span<const PropertyFlagRule> PropertyFlagRules();

	using ParentsTaken = std::array<std::array<bool, static_cast<std::size_t>(Api::ParentLeaves::Count)>, static_cast<std::size_t>(Api::EngineParent::Count)>;
	/** @brief Any thread, after InstallFeatures. */
	const ParentsTaken& RegisteredParents();

	/** @brief Whether a_leaves under a_parent are DCLF's: a feature took the pair. */
	inline bool ParentAdmits(Api::EngineParent a_parent, Api::ParentLeaves a_leaves)
	{
		return RegisteredParents()[static_cast<std::size_t>(a_parent)][static_cast<std::size_t>(a_leaves)];
	}

	using ObjectClassesTaken = std::array<bool, static_cast<std::size_t>(Api::ObjectClass::Count)>;
	/** @brief Any thread, after InstallFeatures. */
	const ObjectClassesTaken& RegisteredObjectClasses();

	/** @brief Whether a_class's objects are DCLF's: a feature took the class at install. */
	inline bool ObjectClassOn(Api::ObjectClass a_class)
	{
		return RegisteredObjectClasses()[static_cast<std::size_t>(a_class)];
	}

	using CategoryRoots = std::array<RE::NiNode* (*)(), static_cast<std::size_t>(Api::ObjectClass::Count)>;
	/** @brief Any thread, after InstallFeatures. */
	const CategoryRoots& RegisteredCategoryRoots();
	using CategoryRootGathers = std::array<void (*)(Api::CategoryRootSink&), static_cast<std::size_t>(Api::ObjectClass::Count)>;
	/** @brief Any thread, after InstallFeatures. A null entry means the class lists no roots this way. */
	const CategoryRootGathers& RegisteredCategoryRootGathers();
	/** @brief Any thread, after InstallFeatures. A null gather means none. */
	const Api::UnheldRootsContribution& RegisteredUnheldRoots();
	/** @brief Any thread, after InstallFeatures. The family whose geometry claim takes a_facts, or empty for none. */
	std::string_view ClaimedBy(const Api::GeometryClaimFacts& a_facts);

	/**
	 * @brief Runs every shading contribution matching a_flags (a_property's shader flags), in registration order, into a_block.
	 * a_fadeNode is the property's live fade node (Lifetime::FadeNodeOf), or null.
	 */
	void DeriveShading(const RE::BSShaderProperty& a_property, std::uint64_t a_flags, const RE::BSFadeNode* a_fadeNode,
		std::span<float, Api::kShadingBlockWords> a_block);
	/** @brief Whether a property with shader flags a_flags has a shading contribution, whose derive reads its fade node. */
	bool DerivesShading(std::uint64_t a_flags);
	/** @brief The feature block's rule from the shading contribution that claims it. Empty when no feature does. */
	struct ShadingBlock
	{
		std::uint32_t objectFlags = 0;
		std::uint32_t blockWords = 0;
		std::span<const Api::ShadingVariable> variables;
		std::uint64_t vsMask = 0;
	};
	/** @brief Any thread, after InstallFeatures. */
	const ShadingBlock& ShadingBlockRule();
	/** @brief Render thread. Fills a_out, zeroed, with every frame-globals contribution's floats. */
	void CaptureFrameGlobals(std::array<float, kFrameGlobalsFloats>& a_out);

	// ---- The Lighting join rules.

	/** @brief Most reference facts. They share the node record's 32 fact bits. Grow it before registering more. */
	inline constexpr std::size_t kReferenceFactSlots = 4;
	/** @brief Most property bits registrations. They share the property record's 16 contributor bits. */
	inline constexpr std::size_t kPropertyBitsSlots = 4;
	/** @brief Most Lighting object flags. Grow it before registering more. */
	inline constexpr std::size_t kLightingObjectFlagSlots = 2;
	/** @brief Number of feature object bit registrations. */
	inline constexpr std::size_t kFeatureObjectBitSlots = 7;
	/** @brief Most derivePass callbacks. */
	inline constexpr std::size_t kLightingPassDeriveSlots = 2;
	/** @brief Pass descriptor bits 3-8, the light counts, which the engine's GetPixelTechnique drops. */
	inline constexpr std::uint32_t kLightingPixelSplitBits = 0x1f8u;
	/** @brief Number of spare bits in a Lighting key. */
	inline constexpr std::uint32_t kLightingKeySpareBits = 3;
	/** @brief Lighting key bit claimants (Api::LightingKeyBits). */
	inline constexpr std::uint32_t kLightingKeyBitsSlots = 2;

	struct ReferenceFactEntry
	{
		std::string name;
		bool none = true;
		decltype(Api::ReferenceFact::sample) sample = nullptr;
		decltype(Api::ReferenceFact::value) value = nullptr;
		std::uint32_t first = 0;
		std::uint32_t width = 1;
	};
	struct PropertyBitsEntry
	{
		std::string name;
		std::uint16_t bits = 0;
		decltype(Api::PropertyBits::capture) capture = nullptr;
		bool ports = false;
	};
	/** @brief The pass rules' masks, ORed across registrations. */
	struct LightingPassMasks
	{
		std::uint32_t pixelKeep = 0;
		std::uint32_t pixelMoveFrom = 0, pixelMoveTo = 0;
		std::uint32_t rawWhen = 0, rawSet = 0, rawFlip = 0;
	};
	/** @brief Every Lighting join rule. Written only during InstallFeatures and read-only after. */
	struct LightingJoinRules
	{
		std::array<ReferenceFactEntry, kReferenceFactSlots> facts{};  // by ReferenceFactId::index
		std::uint32_t factCount = 0;
		std::uint32_t factBits = 0;   // node record fact bits taken
		std::uint32_t factsNone = 0;  // each fact's none value in its bits
		std::array<std::string, SceneCapture::kGeometryExtraSlots> geometryExtras{};  // by GeometryExtraId::index
		std::uint32_t geometryExtraCount = 0;
		float (*projectedValue)(const Api::LightingJoinView& a_view) = nullptr;  // null means 0
		std::array<PropertyBitsEntry, kPropertyBitsSlots> propertyBits{};
		std::uint32_t propertyBitsCount = 0;
		std::uint16_t propertyBitsTaken = 0;
		std::array<Api::LightingObjectFlag, kLightingObjectFlagSlots> objectFlags{};
		std::uint32_t objectFlagCount = 0;
		std::array<Api::FeatureObjectBit, kFeatureObjectBitSlots> featureBits{};
		std::uint32_t featureBitCount = 0;
		std::uint32_t featureBitsTaken = 0;
		std::uint32_t sunCasterExclusions = 0;  // the feature bits that exclude sun casters
		std::uint32_t emissiveScaleBit = 0;     // the feature bit with an emissiveScale, or 0
		decltype(Api::FeatureObjectBit::emissiveScale) emissiveScale = nullptr;
		std::array<Api::LightingKeyBits, kLightingKeyBitsSlots> keyBits{};
		std::uint32_t keyBitsCount = 0;
		LightingPassMasks passMasks{};
		std::array<decltype(Api::LightingPassRules::derivePass), kLightingPassDeriveSlots> derives{};
		std::uint32_t deriveCount = 0;
	};
	/** @brief Any thread, after InstallFeatures. */
	const LightingJoinRules& RegisteredLightingJoinRules();

	/** @brief Every reference fact of a_reference, one bit each. Runs in a copy group member. A null reference gives each fact's none value. */
	std::uint32_t ReferenceFactsOf(const RE::TESObjectREFR* a_reference);
	/** @brief The facts of a node without a reference. */
	inline std::uint32_t ReferenceFactsNone() { return RegisteredLightingJoinRules().factsNone; }
	/** @brief The geometry extra data names the geometry capture reads, by GeometryExtraId::index. */
	inline std::span<const std::string> GeometryExtraNames()
	{
		const auto& rules = RegisteredLightingJoinRules();
		return { rules.geometryExtras.data(), rules.geometryExtraCount };
	}
	/** @brief What the registered projected value gives a_view's ProjectedUV colour row, or 0. */
	inline float ProjectedValueOf(const Api::LightingJoinView& a_view)
	{
		const auto value = RegisteredLightingJoinRules().projectedValue;
		return value ? value(a_view) : 0.0f;
	}
	/** @brief Every property bits capture's bits of a_property. */
	std::uint16_t CapturePropertyBits(const RE::BSShaderProperty& a_property, bool a_port);
	/** @brief Per join. The object flags whose applies holds for a_view. */
	std::uint32_t LightingObjectFlagsOf(const Api::LightingJoinView& a_view);
	/** @brief Per join. The feature object bits whose applies holds for a_view. */
	std::uint32_t FeatureObjectBitsOf(const Api::LightingJoinView& a_view, bool a_port);
	/** @brief The record flags paired with a_featureBits (Api::FeatureObjectBit::recordFlag). */
	inline std::uint32_t FeatureRecordFlagsOf(std::uint32_t a_featureBits)
	{
		const auto& rules = RegisteredLightingJoinRules();
		std::uint32_t flags = 0;
		for (std::uint32_t i = 0; i < rules.featureBitCount; ++i)
			flags |= (a_featureBits & rules.featureBits[i].bit) ? rules.featureBits[i].recordFlag : 0u;
		return flags;
	}
	/** @brief The feature object bit whose objects' emissive colour is scaled, and its scale now. No bit without a registration. */
	struct EmissiveScale
	{
		std::uint32_t bit = 0;
		float scale = 1.0f;

		float Of(std::uint32_t a_featureBits) const { return (a_featureBits & bit) ? scale : 1.0f; }
	};
	/** @brief Per scene walk. */
	EmissiveScale CurrentEmissiveScale(bool a_interior);
	/**
	 * @brief Render thread, in a shadow commit's hooks: adds a_bits to the feature bits this frame's sun views drop casters by. Each
	 * shadow commit starts with none.
	 */
	void ExcludeSunCasters(std::uint32_t a_bits);
	/** @brief Render thread. The feature bits this frame's sun views drop casters by (BuildDrawsLatch::viewExcludedFeatureBits). */
	std::uint32_t FrameSunCasterExclusions();
	/** @brief Render thread, at a shadow commit's start. Clears the frame's caster exclusions and caster clip textures. */
	void ResetFrameSunCasterExclusions();
	/**
	 * @brief Render thread. While on, the sun cascades draw their casters with window-clip pipelines, whose casters a view's clip
	 * texture discards where they lie sunward of a window pane (Interior Sun). Taken at the next frame's shadow capture.
	 */
	void SetSunWindowClip(bool a_on);
	/** @brief Render thread. What SetSunWindowClip last set. */
	bool SunWindowClip();
	/** @brief Render thread, in a shadow commit's hooks: the clip textures the sun needs this cell are not made yet. The load hold waits on it. */
	void SetSunWindowMapsPending(bool a_pending);
	/** @brief Render thread. What SetSunWindowMapsPending last set. */
	bool SunWindowMapsPending();
	/** @brief How the shadow views (the sun's and the local lights', not the occlusion maps) cull their casters' back faces this frame. */
	struct CasterCulling
	{
		// The views' unculled pipelines are kept ready, so `unculled` can change without a caster missing.
		bool ready = false;
		// Casters draw without culling, except those with kShadowKeepsCulling. Only with `ready`.
		bool unculled = false;
	};
	/** @brief At install. a_rule is asked once a frame on the render thread, before the shadow views are captured. */
	void SetCasterCullingRule(CasterCulling (*a_rule)());
	/** @brief Any thread, after install. */
	bool HasCasterCullingRule();
	/** @brief Render thread. The rule's answer for this frame, or the engine's culling without one. */
	CasterCulling FrameCasterCulling();
	/** @brief The clip texture index a view block carries when its view has none this frame. */
	inline constexpr std::uint32_t kNoCasterClipTexture = ~0u;
	/** @brief A view's caster clip texture: its heap index and its texels per pixel of the view. */
	struct CasterClipTexture
	{
		std::uint32_t index = kNoCasterClipTexture;
		float scale = 1.0f;
	};
	/** @brief Render thread, in a shadow commit's hooks: the caster clip texture of the view in shadow slot a_slot. */
	void SetSunCasterClipTexture(std::uint32_t a_slot, CasterClipTexture a_texture);
	/** @brief Render thread. The clip texture SetSunCasterClipTexture set for a_slot this frame, else none (kNoCasterClipTexture). */
	CasterClipTexture SunCasterClipTexture(std::uint32_t a_slot);
	/**
	 * @brief Any thread, at install. The published ids of the caster clip textures, which the shadow draws declare as reads in
	 * every graph, so the graph orders their writes first.
	 */
	void SetSunCasterClipIds(std::span<const std::string_view> a_ids);
	/** @brief Any thread, after install. */
	std::span<const std::string_view> SunCasterClipIds();
	/** @brief Any thread, after InstallFeatures. The feature bits a sun view can drop its casters by. */
	inline std::uint32_t SunCasterExclusionBits() { return RegisteredLightingJoinRules().sunCasterExclusions; }
	/** @brief The record flags paired with a_objectFlags' Lighting object flags. */
	inline std::uint32_t LightingRecordFlagsOf(std::uint32_t a_objectFlags)
	{
		const auto& rules = RegisteredLightingJoinRules();
		std::uint32_t flags = 0;
		for (std::uint32_t i = 0; i < rules.objectFlagCount; ++i)
			flags |= (a_objectFlags & rules.objectFlags[i].objectFlag) ? rules.objectFlags[i].recordFlag : 0u;
		return flags;
	}
	/** @brief Per join. The Lighting key's spare bits for a_view, or 0 without a claimant. */
	std::uint32_t LightingKeyBitsOf(const Api::LightingJoinView& a_view);
	/** @brief Per new pipeline key. The extraFeatureDescriptor for a_keyBits: every claimant's bits, or 0 without one. */
	std::uint32_t LightingKeyPermutation(std::uint32_t a_keyBits);
	inline const LightingPassMasks& LightingPassRule() { return RegisteredLightingJoinRules().passMasks; }
	/** @brief The pixel split bits PixelDescriptorFromPass clears. */
	inline std::uint32_t LightingPixelDropped() { return kLightingPixelSplitBits & ~LightingPassRule().pixelKeep; }
	/** @brief a_raw with the raw technique rule applied. */
	inline std::uint32_t LightingRawTechnique(std::uint32_t a_raw)
	{
		const auto& rule = LightingPassRule();
		if (a_raw & rule.rawWhen) {
			a_raw |= rule.rawSet;
			a_raw ^= rule.rawFlip;
		}
		return a_raw;
	}
	/** @brief Per derive. a_pass after every derivePass, in registration order. */
	std::uint32_t DeriveLightingPass(std::uint32_t a_pass, const Api::LightingJoinView& a_view);
}
